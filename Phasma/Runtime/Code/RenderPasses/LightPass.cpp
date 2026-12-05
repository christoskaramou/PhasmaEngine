#include "LightPass.h"
#include "GlobalIlluminationPass.h"
#include "MaterialThinPass.h"
#include "ReflectionPass.h"
#include "ScreenProbePass.h"
#include "API/Buffer.h"
#include "Render/SceneRenderTargets.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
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
        bool ProbeLightingActive(uint32_t frame)
        {
            auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
            auto *scene = GetActiveScene();
            return Settings::Get<SceneSettings>().global_illumination && gi && scene && scene->GetTLAS() && gi->GetProbeUniform(frame);
        }

        // The screen probe irradiance the opaque lighting pass reads this frame (ScreenProbePass runs whenever GI
        // does in raster), or null.
        Image *ActiveScreenIrradiance(uint32_t frame)
        {
            auto *screenProbes = GetGlobalComponent<ScreenProbePass>();
            return ProbeLightingActive(frame) && screenProbes ? screenProbes->GetIrradiance() : nullptr;
        }

        // The reflections the opaque lighting pass reads this frame (ReflectionPass runs with the screen probes), or null.
        Image *ActiveReflections(uint32_t frame)
        {
            auto *reflections = GetGlobalComponent<ReflectionPass>();
            return ActiveScreenIrradiance(frame) && reflections ? reflections->GetSpecular() : nullptr;
        }

        // False without a bake (the normal case) or for one this build cannot read.
        bool ReadBakedProbes(const std::filesystem::path &path,
                             GlobalIlluminationPass::BakedProbesHeader &header,
                             std::vector<uint16_t> &texels)
        {
            using Baked = GlobalIlluminationPass;
            texels.resize(size_t(Baked::kBakedWidth) * Baked::kBakedHeight * 4);

            // FileSystem serves the game pack in an exported game and loose files otherwise.
            FileSystem file(PathUtf8(path), std::ios_base::in);
            const size_t texelBytes = texels.size() * sizeof(uint16_t);
            if (!file.IsOpen() || file.Size() < sizeof(header) + texelBytes)
                return false;

            const std::vector<uint8_t> bytes = file.ReadAllBytes();
            std::memcpy(&header, bytes.data(), sizeof(header));
            std::memcpy(texels.data(), bytes.data() + sizeof(header), texelBytes);

            const bool valid = std::memcmp(header.magic, "PEGI", 4) == 0 &&
                               header.version == Baked::kBakedVersion &&
                               header.width == Baked::kBakedWidth &&
                               header.height == Baked::kBakedHeight &&
                               header.uniforms.gridSize == 8 &&
                               header.uniforms.cascadeCount == 1;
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
                .stageFlags = PE_STAGE_FRAGMENT_SHADER,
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
            Image *baked = opaque->LoadBakedProbes();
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

            const size_t offset = RHII.AlignUniform(sizeof(LightPassUBO));
            BufferRange range{};
            range.data = const_cast<GlobalIlluminationPass::ProbeUniforms *>(&opaque->GetBakedUniforms());
            range.size = sizeof(GlobalIlluminationPass::ProbeUniforms);
            range.offset = offset;
            uniform->Copy(1, &range, false);

            set->SetBuffer(kBakedVolumeBinding, uniform, offset, GlobalIlluminationPass::kUniformBytes);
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
                if (!sets.empty() && sets[0])
                    BindBakedProbes(sets[0], fallbackUniform, force);

                return;
            }

            auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
            const bool active = ProbeLightingActive(frame);
            auto *fallback = RequireActiveSceneRendererHost().GetIBL_LUT();
            auto *set = sets[3];
            auto *uniform = active ? gi->GetProbeUniform(frame) : fallbackUniform;
            ImageView *screenView = screen ? screen->GetSRV() : fallback->GetSRV();
            ImageView *reflectionView = reflections ? reflections->GetSRV() : fallback->GetSRV();
            const auto &bound = set->GetBoundResources();
            auto isBound = [&bound](uint32_t binding, auto matches)
            { return std::any_of(bound.begin(), bound.end(), [&](const auto &info)
                                 { return info.binding == binding && matches(info); }); };
            if (!force && isBound(0, [uniform](const auto &info)
                                  { return !info.buffers.empty() && info.buffers[0] == uniform; }) &&
                (!set->HasBinding(4) || isBound(4, [screenView](const auto &info)
                                                { return !info.views.empty() && info.views[0] == screenView; })) &&
                (!set->HasBinding(5) || isBound(5, [reflectionView](const auto &info)
                                                { return !info.views.empty() && info.views[0] == reflectionView; })))
                return;
            set->SetBuffer(0, uniform,
                           active ? 0 : RHII.AlignUniform(sizeof(LightPassUBO)), active ? 0 : GlobalIlluminationPass::kUniformBytes);
            set->SetImageView(1, active ? gi->GetIrradianceHistory()->GetSRV() : fallback->GetSRV());
            set->SetImageView(2, active ? gi->GetDistanceHistory()->GetSRV() : fallback->GetSRV());
            set->SetSampler(3, fallback->GetSampler());
            if (set->HasBinding(4))
                set->SetImageView(4, screenView);
            if (set->HasBinding(5))
                set->SetImageView(5, reflectionView);
            set->Update();
        }

        void ReadProbeLighting(RGBuilder &builder)
        {
            auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
            auto *scene = GetActiveScene();
            if (Settings::Get<SceneSettings>().global_illumination && gi && scene && scene->GetTLAS() && gi->GetIrradianceHistory())
            {
                builder.Read(gi->GetIrradianceHistory());
                builder.Read(gi->GetDistanceHistory());
            }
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
                                                const std::string &namePrefix)
        {
            const uint32_t cascadeCount = std::max(1u, Settings::Get<SceneSettings>().num_cascades);
            const uint32_t frameCount = RHII.GetSwapchainImageCount();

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

            if (uniforms.size() != frameCount)
            {
                for (auto *&uniform : uniforms)
                    Buffer::Destroy(uniform);
                uniforms.resize(frameCount, nullptr);

                for (auto *&uniform : uniforms)
                {
                    uniform = Buffer::Create({
                        .size = RHII.AlignUniform(cascadeCount * sizeof(mat4)),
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
            const uint32_t frameCount = RHII.GetSwapchainImageCount();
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

        bool ShadowsActive(const ShadowPass &shadows)
        {
            return !SceneUsesVirtualShadowMaps() &&
                   Settings::Get<SceneSettings>().shadows &&
                   SceneSettingsActive() &&
                   shadows.HasLiveResources();
        }

        bool VirtualShadowsActive(const VirtualShadowMapPass *vsm)
        {
            return vsm &&
                   SceneUsesVirtualShadowMaps() &&
                   SceneSettingsActive() &&
                   vsm->HasLiveResources();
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
            const uint32_t frameCount = RHII.GetSwapchainImageCount();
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

            set->SetBuffer(11, vsmUniform);
            if (set->HasBinding(12))
                set->SetBuffer(12, vsmPageTable);
            if (set->HasBinding(13) && vsmAtlas)
                set->SetImageView(13, vsmAtlas->GetSRV());
        }

        // PushConstants_Lighting::shadow_tint: ShadowPass draws the tint maps when the scene has Transmission meshes.
        uint32_t ShadowTintActive(const ShadowPass &shadows)
        {
            return ShadowsActive(shadows) && GetActiveScene()->HasTransmissionMeshes() ? 1u : 0u;
        }

        std::vector<ImageView *> GetLiveShadowViews(const ShadowPass &shadows)
        {
            return shadows.GetTextureViews();
        }

        // Depth maps, then tint maps: one array at binding 1, or on the web (Lighting.hlsl, decision 10) each cascade's
        // depth map at binding 3 + k and its tint map at 7 + k.
        void BindShadowViews(Descriptor *set, const std::vector<ImageView *> &views)
        {
            if (set->HasBinding(1))
            {
                set->SetImageViews(1, views, {});
                return;
            }

            const size_t cascades = views.size() / 2;
            for (size_t k = 0; k < cascades; k++)
            {
                set->SetImageView(static_cast<uint32_t>(3 + k), views[k]);
                set->SetImageView(static_cast<uint32_t>(7 + k), views[cascades + k]);
            }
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
        void SetLightingPushConstants(CommandBuffer *cmd, Image *viewport, uint32_t passType)
        {
            const auto &gSettings = Settings::Get<SceneSettings>();
            const uint32_t shadowmapCascades = gSettings.num_cascades;
            ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
            const bool shadowsAvailable = ShadowsActive(shadows);
            Scene &scene = *GetActiveScene();

            cmd->SetConstantAt(0, (uint32_t)scene.GetPointLights().size()); // num point lights
            cmd->SetConstantAt(1, (uint32_t)scene.GetSpotLights().size());  // num spot lights
            cmd->SetConstantAt(2, (uint32_t)scene.GetAreaLights().size());  // num area lights
            cmd->SetConstantAt(3, ShadowTintActive(shadows));               // shadow tint maps drawn
            cmd->SetConstantAt(4, viewport->GetWidth_f());                  // framebuffer width
            cmd->SetConstantAt(5, viewport->GetHeight_f());                 // framebuffer height
            cmd->SetConstantAt(6, passType);                                // is transparent pass

            for (uint32_t i = 0; i < shadowmapCascades; i++)
            {
                // shadowmap cascade distances
                cmd->SetConstantAt(i + 8, shadowsAvailable ? shadows.GetCascadeViewZ(i) : 0.0f);
            }

            for (uint32_t i = 0; i < shadowmapCascades; i++)
            {
                // cascade world-space texel sizes
                cmd->SetConstantAt(i + 12, shadowsAvailable ? shadows.GetCascadeTexelSizeWorld(i) : 0.0f);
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
                ((SceneUsesClusterVisBuffer() && gSettings.cluster_debug_mode > 0) ? 0x100u : 0u);
            cmd->SetConstantAt(20, shadowDebugAndFlags);
        }

        std::string DefinesKey(const std::vector<Define> &defines)
        {
            std::string key;
            for (const Define &define : defines)
                key += define.name + "=" + define.value + ";";

            return key;
        }

        Image *ActiveAmbientOcclusionTarget(SceneRendererHost &renderer, const PostProcessProfile &pp)
        {
            if (pp.gtao)
                return renderer.GetRenderTarget("gtao");

            if (pp.ssao)
                return renderer.GetRenderTarget("ssao");

            return nullptr;
        }

        uint32_t EncodeAmbientOcclusionFlags(const PostProcessProfile &pp, const Image *aoRT)
        {
#if defined(PE_ANDROID)
            (void)pp;
            (void)aoRT;
            return 0u;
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
    } // namespace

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

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].image = m_viewportRT;
        m_attachments[0].loadOp = PE_LOAD_OP_CLEAR;

        m_uniforms.resize(RHII.GetSwapchainImageCount());
        EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                           m_shadowFallbackTexture,
                                           m_shadowFallbackSampler,
                                           m_shadowFallbackViews,
                                           "LightOpaque");
        EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, "LightOpaque");
        EnsureForwardPlusFallbackResources(m_forwardPlusFallbackTileData,
                                           m_forwardPlusFallbackLightIndices,
                                           "LightOpaque");
    }

    void LightOpaquePass::UpdatePassInfo()
    {
        static std::once_flag webEditorBake;
        std::call_once(webEditorBake, BakeWebEditorLightingVariants);

        const std::vector<Define> definesFrag = LightingDefines();

        // Opaque light pass
        m_passInfo->name = "lighting_opaque_pipeline";
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl", .entryPoint = "mainVS", .stage = PE_SHADER_STAGE_VERTEX, .defines = std::vector<Define>{}});
        m_passInfo->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Gbuffer/LightingPS.hlsl", .entryPoint = "mainPS", .stage = PE_SHADER_STAGE_FRAGMENT, .defines = definesFrag});
        m_passInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_passInfo->cullMode = PE_CULL_MODE_NONE;
        m_passInfo->colorBlendAttachments = {BlendState::Default};
        m_passInfo->colorFormats = {m_viewportRT->GetFormat()};
        m_passInfo->depthTestEnable = false;
        m_passInfo->depthWriteEnable = false;
        m_passInfo->stencilTestEnable = false;
        m_passInfo->Update();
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
        // Scene loads and pipeline edits refresh this pass even while it is released (no uniforms).
        if (m_uniforms.empty())
            return;

        ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
        const VirtualShadowMapPass *vsm = GetGlobalComponent<VirtualShadowMapPass>();
        const bool useShadowResources = ShadowsActive(shadows);
        const bool useVsmResources = VirtualShadowsActive(vsm);
        EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                           m_shadowFallbackTexture,
                                           m_shadowFallbackSampler,
                                           m_shadowFallbackViews,
                                           "LightOpaque");
        EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, "LightOpaque");
        EnsureForwardPlusFallbackResources(m_forwardPlusFallbackTileData,
                                           m_forwardPlusFallbackLightIndices,
                                           "LightOpaque");
        const std::vector<ImageView *> shadowViews = useShadowResources ? GetLiveShadowViews(shadows) : m_shadowFallbackViews;
        Sampler *shadowSampler = useShadowResources ? shadows.GetSampler() : m_shadowFallbackSampler;

        SceneRendererHost &renderer = RequireActiveSceneRendererHost();
        const SkyBox &skybox = renderer.GetSkyBox();

        Scene &scene = *GetActiveScene();
        const bool forwardPlusEnabled = Settings::Get<SceneSettings>().forward_plus;
        bool boundForwardPlusResources = true;
        m_boundAO.resize(RHII.GetSwapchainImageCount(), nullptr);
        m_boundLightStorage.resize(RHII.GetSwapchainImageCount(), nullptr);
        for (uint32_t i = 0; i < RHII.GetSwapchainImageCount(); i++)
        {
            auto *ibl_brdf_lut = renderer.GetIBL_LUT();
            auto &sets = m_passInfo->GetDescriptors(i);

            auto *DSet = sets[0];
            Image *ssaoRT = m_ssaoRT ? m_ssaoRT : m_albedoRT;
            DSet->SetImageView(0, m_depthStencilRT->GetSRV(), m_depthStencilRT->GetSampler());
            DSet->SetImageView(1, m_normalRT->GetSRV(), m_normalRT->GetSampler());
            DSet->SetImageView(2, m_albedoRT->GetSRV(), m_albedoRT->GetSampler());
            DSet->SetImageView(3, m_srmRT->GetSRV(), m_srmRT->GetSampler());
            DSet->SetBuffer(4, scene.GetLightUniform(i));
            DSet->SetImageView(5, ssaoRT->GetSRV(), ssaoRT->GetSampler());
            DSet->SetImageView(6, m_emissiveRT->GetSRV(), m_emissiveRT->GetSampler());
            DSet->SetBuffer(7, m_uniforms[i]);
            DSet->SetImageView(8, m_transparencyRT->GetSRV(), m_transparencyRT->GetSampler());
            DSet->SetImageView(9, ibl_brdf_lut->GetSRV(), ibl_brdf_lut->GetSampler());
            DSet->SetBuffer(10, scene.GetLightStorage(i));
            m_boundAO[i] = ssaoRT;
            m_boundLightStorage[i] = scene.GetLightStorage(i);
            const bool frameBoundForwardPlusResources =
                SetForwardPlusDescriptors(DSet, i, m_forwardPlusFallbackTileData, m_forwardPlusFallbackLightIndices);
            boundForwardPlusResources = boundForwardPlusResources && frameBoundForwardPlusResources;
            BindProbeLighting(*m_passInfo, m_uniforms[i], i, true, ActiveScreenIrradiance(i), ActiveReflections(i));
            DSet->Update();

            // Set 1 is null when the shader declares no shadow bindings.
            if (auto *DSetShadows = sets[1])
            {
                Buffer *shadowUniform = useShadowResources ? shadows.GetUniform(i) : m_shadowFallbackUniforms[i];
                DSetShadows->SetBuffer(0, shadowUniform);
                BindShadowViews(DSetShadows, shadowViews);
                DSetShadows->SetSampler(2, shadowSampler);
                BindVsmDescriptors(DSetShadows,
                                   i,
                                   vsm,
                                   useVsmResources,
                                   m_vsmFallbackUniforms,
                                   m_vsmFallbackPageTable,
                                   m_shadowFallbackTexture);
                DSetShadows->Update();
            }

            auto *DSetSkybox = sets[2];
            DSetSkybox->SetImageView(0, skybox.GetCubeMap()->GetSRV(), skybox.GetCubeMap()->GetSampler());
            DSetSkybox->Update();
        }

        m_boundShadowsAvailable = useShadowResources;
        m_boundVsmAvailable = useVsmResources;
        m_boundVsmAtlas = useVsmResources ? vsm->GetPhysicalAtlas() : nullptr;
        m_boundForwardPlusEnabled = forwardPlusEnabled && boundForwardPlusResources;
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
        Image *vsmAtlas = vsmAvailable ? vsm->GetPhysicalAtlas() : nullptr;
        const bool forwardPlusEnabled = gSettings.forward_plus;
        const uint32_t frame = RHII.GetFrameIndex();
        const bool lightStorageMoved =
            frame >= m_boundLightStorage.size() || m_boundLightStorage[frame] != GetActiveScene()->GetLightStorage(frame);
        Image *aoRT = ActiveAmbientOcclusionTarget(renderer, pp);
        m_ssaoRT = aoRT;
        const bool shadowBindingsChanged = shadowsAvailable != m_boundShadowsAvailable ||
                                           vsmAvailable != m_boundVsmAvailable ||
                                           vsmAtlas != m_boundVsmAtlas;
        if (shadowBindingsChanged || forwardPlusEnabled != m_boundForwardPlusEnabled || lightStorageMoved)
        {
            UpdateDescriptorSets();
        }
        else
        {
            Image *boundAO = aoRT ? aoRT : m_albedoRT;
            if (boundAO && (frame >= m_boundAO.size() || m_boundAO[frame] != boundAO))
            {
                m_boundAO.resize(RHII.GetSwapchainImageCount(), nullptr);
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
        m_ubo.camForward = vec4(camera->GetFront(), 0.0f);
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
        m_ubo.fog_density = gSettings.fog ? gSettings.fog_density : 0.0f;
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
    }

    void LightOpaquePass::DeclareInputs(RGBuilder &builder)
    {
        ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
        const bool shadowsEnabled = ShadowsActive(shadows);

        builder.Read(m_depthStencilRT);
        builder.Read(m_normalRT);
        builder.Read(m_albedoRT);
        builder.Read(m_srmRT);
        builder.Read(m_emissiveRT);
        if (Image *aoRT = ActiveAmbientOcclusionTarget(RequireActiveSceneRendererHost(), ActivePostProcessProfile()))
            builder.Read(aoRT);
        builder.Read(m_transparencyRT);
        ReadProbeLighting(builder);
        if (Image *screenIrradiance = ActiveScreenIrradiance(RHII.GetFrameIndex()))
            builder.Read(screenIrradiance);
        if (Image *reflections = ActiveReflections(RHII.GetFrameIndex()))
            builder.Read(reflections);
        ReadForwardPlusTiles(builder);

        if (shadowsEnabled)
        {
            for (auto *tex : shadows.GetTextures())
                builder.Read(tex);
        }

        if (const auto *vsm = GetGlobalComponent<VirtualShadowMapPass>(); VirtualShadowsActive(vsm))
        {
            builder.Read(vsm->GetPhysicalAtlas());
            builder.ReadBuffer(vsm->GetPageTableBuffer());
        }
    }

    void LightOpaquePass::ExecutePass(CommandBuffer *cmd)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        AddForwardPlusReadBarriers(cmd, frame);
        SetLightingPushConstants(cmd, m_viewportRT, 0u);

        cmd->BeginPass(1, m_attachments.data(), "LightOpaquePass");
        cmd->BindPipeline(*m_passInfo);
        cmd->SetViewport(0.f, 0.f, m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_viewportRT->GetWidth(), m_viewportRT->GetHeight());
        cmd->PushConstants();
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();
    }

    void LightOpaquePass::Resize(uint32_t width, uint32_t height)
    {
        Init();
        UpdateDescriptorSets();
    }

    Image *LightOpaquePass::LoadBakedProbes()
    {
        Scene *scene = GetActiveScene();
        const bool giEnabled = scene && Settings::Get<SceneSettings>().global_illumination;
        std::filesystem::path path = giEnabled ? scene->GetScenePath() : std::filesystem::path{};
        path.replace_extension(".pegi");
        if (path == m_bakedPath)
            return m_bakedProbes;

        m_bakedPath = path;
        if (m_bakedProbes)
        {
            // In-flight lighting descriptors may still reference the previous scene's atlas.
            RHII.AddToDeletionQueue([old = std::exchange(m_bakedProbes, nullptr)]() mutable
                                    { Image::Destroy(old); });
        }

        m_bakedUniforms = {};
        m_bakedUniforms.gridSize = 0;
        m_bakedUniforms.cascadeCount = 0;
        m_bakedUniforms.intensity = 0.f;

        GlobalIlluminationPass::BakedProbesHeader header{};
        std::vector<uint16_t> texels;
        if (!ReadBakedProbes(path, header, texels))
            return nullptr;

        m_bakedProbes = UploadBakedProbes(texels);
        m_bakedUniforms = header.uniforms;
        PE_INFO("[GI] loaded baked probes %s", path.string().c_str());
        return m_bakedProbes;
    }

    void LightOpaquePass::Destroy()
    {
        Image::Destroy(m_bakedProbes);
        m_bakedProbes = nullptr;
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

        m_uniforms.resize(RHII.GetSwapchainImageCount());
        EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                           m_shadowFallbackTexture,
                                           m_shadowFallbackSampler,
                                           m_shadowFallbackViews,
                                           "LightTransparent");
        EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, "LightTransparent");
        EnsureForwardPlusFallbackResources(m_forwardPlusFallbackTileData,
                                           m_forwardPlusFallbackLightIndices,
                                           "LightTransparent");
    }

    void LightTransparentPass::UpdatePassInfo()
    {
        const std::vector<Define> definesFrag{
            Define{"SHADOWMAP_CASCADES", std::to_string(Settings::Get<SceneSettings>().num_cascades)},
            Define{"SHADOWMAP_SIZE", std::to_string((float)Settings::Get<SceneSettings>().shadow_map_size)},
            Define{"SHADOWMAP_TEXEL_SIZE", std::to_string(1.0f / (float)Settings::Get<SceneSettings>().shadow_map_size)},
            Define{"FORWARD_PLUS_TILE_SIZE", std::to_string(ForwardPlusLightCullingPass::TileSize)},
            Define{"FORWARD_PLUS_MAX_LIGHTS_PER_TILE", std::to_string(ForwardPlusLightCullingPass::MaxLightsPerTile)}};

        m_passInfo->name = "lighting_transparent_pipeline";
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl", .entryPoint = "mainVS", .stage = PE_SHADER_STAGE_VERTEX, .defines = std::vector<Define>{}});
        m_passInfo->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Gbuffer/LightingPS.hlsl", .entryPoint = "mainPS", .stage = PE_SHADER_STAGE_FRAGMENT, .defines = definesFrag});
        m_passInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_passInfo->cullMode = PE_CULL_MODE_NONE;
        m_passInfo->colorBlendAttachments = {BlendState::Default};
        m_passInfo->blendEnable = true;
        m_passInfo->colorFormats = {m_viewportRT->GetFormat()};
        m_passInfo->depthTestEnable = false;
        m_passInfo->depthWriteEnable = false;
        m_passInfo->Update();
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
        // Scene loads and pipeline edits refresh this pass even while it is released (no uniforms).
        if (m_uniforms.empty())
            return;

        ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
        const VirtualShadowMapPass *vsm = GetGlobalComponent<VirtualShadowMapPass>();
        const bool useShadowResources = ShadowsActive(shadows);
        const bool useVsmResources = VirtualShadowsActive(vsm);
        EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                           m_shadowFallbackTexture,
                                           m_shadowFallbackSampler,
                                           m_shadowFallbackViews,
                                           "LightTransparent");
        EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, "LightTransparent");
        EnsureForwardPlusFallbackResources(m_forwardPlusFallbackTileData,
                                           m_forwardPlusFallbackLightIndices,
                                           "LightTransparent");
        const std::vector<ImageView *> shadowViews = useShadowResources ? GetLiveShadowViews(shadows) : m_shadowFallbackViews;
        Sampler *shadowSampler = useShadowResources ? shadows.GetSampler() : m_shadowFallbackSampler;

        SceneRendererHost &renderer = RequireActiveSceneRendererHost();
        const SkyBox &skybox = renderer.GetSkyBox();

        const bool forwardPlusEnabled = Settings::Get<SceneSettings>().forward_plus;
        bool boundForwardPlusResources = true;
        m_boundAO.resize(RHII.GetSwapchainImageCount(), nullptr);
        m_boundLightStorage.resize(RHII.GetSwapchainImageCount(), nullptr);
        for (uint32_t i = 0; i < RHII.GetSwapchainImageCount(); i++)
        {
            auto &sets = m_passInfo->GetDescriptors(i);

            auto *DSet = sets[0];
            Image *ssaoRT = m_ssaoRT ? m_ssaoRT : m_albedoRT;
            DSet->SetImageView(0, m_depthStencilRT->GetSRV(), m_depthStencilRT->GetSampler());
            DSet->SetImageView(1, m_normalRT->GetSRV(), m_normalRT->GetSampler());
            DSet->SetImageView(2, m_albedoRT->GetSRV(), m_albedoRT->GetSampler());
            DSet->SetImageView(3, m_srmRT->GetSRV(), m_srmRT->GetSampler());
            DSet->SetBuffer(4, GetActiveScene()->GetLightUniform(i));
            DSet->SetImageView(5, ssaoRT->GetSRV(), ssaoRT->GetSampler());
            DSet->SetImageView(6, m_emissiveRT->GetSRV(), m_emissiveRT->GetSampler());
            DSet->SetBuffer(7, m_uniforms[i]);
            DSet->SetImageView(8, m_transparencyRT->GetSRV(), m_transparencyRT->GetSampler());
            auto *ibl_brdf_lut = renderer.GetIBL_LUT();
            DSet->SetImageView(9, ibl_brdf_lut->GetSRV(), ibl_brdf_lut->GetSampler());
            DSet->SetBuffer(10, GetActiveScene()->GetLightStorage(i));
            m_boundAO[i] = ssaoRT;
            m_boundLightStorage[i] = GetActiveScene()->GetLightStorage(i);
            const bool frameBoundForwardPlusResources =
                SetForwardPlusDescriptors(DSet, i, m_forwardPlusFallbackTileData, m_forwardPlusFallbackLightIndices);
            boundForwardPlusResources = boundForwardPlusResources && frameBoundForwardPlusResources;
            BindProbeLighting(*m_passInfo, m_uniforms[i], i, true);
            DSet->Update();

            // Set 1 is null when the shader declares no shadow bindings.
            if (auto *DSetShadows = sets[1])
            {
                Buffer *shadowUniform = useShadowResources ? shadows.GetUniform(i) : m_shadowFallbackUniforms[i];
                DSetShadows->SetBuffer(0, shadowUniform);
                BindShadowViews(DSetShadows, shadowViews);
                DSetShadows->SetSampler(2, shadowSampler);
                BindVsmDescriptors(DSetShadows,
                                   i,
                                   vsm,
                                   useVsmResources,
                                   m_vsmFallbackUniforms,
                                   m_vsmFallbackPageTable,
                                   m_shadowFallbackTexture);
                DSetShadows->Update();
            }

            auto *DSetSkybox = sets[2];
            DSetSkybox->SetImageView(0, skybox.GetCubeMap()->GetSRV(), skybox.GetCubeMap()->GetSampler());
            DSetSkybox->Update();
        }

        m_boundShadowsAvailable = useShadowResources;
        m_boundVsmAvailable = useVsmResources;
        m_boundVsmAtlas = useVsmResources ? vsm->GetPhysicalAtlas() : nullptr;
        m_boundForwardPlusEnabled = forwardPlusEnabled && boundForwardPlusResources;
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
        Image *vsmAtlas = vsmAvailable ? vsm->GetPhysicalAtlas() : nullptr;
        const bool forwardPlusEnabled = gSettings.forward_plus;
        const uint32_t frame = RHII.GetFrameIndex();
        const bool lightStorageMoved =
            frame >= m_boundLightStorage.size() || m_boundLightStorage[frame] != GetActiveScene()->GetLightStorage(frame);
        Image *aoRT = ActiveAmbientOcclusionTarget(renderer, pp);
        m_ssaoRT = aoRT;
        const bool shadowBindingsChanged = shadowsAvailable != m_boundShadowsAvailable ||
                                           vsmAvailable != m_boundVsmAvailable ||
                                           vsmAtlas != m_boundVsmAtlas;
        if (shadowBindingsChanged || forwardPlusEnabled != m_boundForwardPlusEnabled || lightStorageMoved)
        {
            UpdateDescriptorSets();
        }
        else
        {
            Image *boundAO = aoRT ? aoRT : m_albedoRT;
            if (boundAO && (frame >= m_boundAO.size() || m_boundAO[frame] != boundAO))
            {
                m_boundAO.resize(RHII.GetSwapchainImageCount(), nullptr);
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
        m_ubo.camForward = vec4(camera->GetFront(), 0.0f);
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
        m_ubo.fog_density = gSettings.fog ? gSettings.fog_density : 0.0f;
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
        ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
        const bool shadowsEnabled = ShadowsActive(shadows);

        builder.Read(m_depthStencilRT);
        builder.Read(m_normalRT);
        builder.Read(m_albedoRT);
        builder.Read(m_srmRT);
        builder.Read(m_emissiveRT);
        if (Image *aoRT = ActiveAmbientOcclusionTarget(RequireActiveSceneRendererHost(), ActivePostProcessProfile()))
            builder.Read(aoRT);
        builder.Read(m_transparencyRT);
        ReadProbeLighting(builder);
        ReadForwardPlusTiles(builder);

        if (shadowsEnabled)
        {
            for (auto *tex : shadows.GetTextures())
                builder.Read(tex);
        }

        if (const auto *vsm = GetGlobalComponent<VirtualShadowMapPass>(); VirtualShadowsActive(vsm))
        {
            builder.Read(vsm->GetPhysicalAtlas());
            builder.ReadBuffer(vsm->GetPageTableBuffer());
        }
    }

    void LightTransparentPass::ExecutePass(CommandBuffer *cmd)
    {
        uint32_t shadowmapCascades = Settings::Get<SceneSettings>().num_cascades;
        const auto &gSettings = Settings::Get<SceneSettings>();
        ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
        const bool shadowsAvailable = ShadowsActive(shadows);

        Scene &scene = *GetActiveScene();
        const uint32_t frame = RHII.GetFrameIndex();
        AddForwardPlusReadBarriers(cmd, frame);

        cmd->SetConstantAt(0, (uint32_t)scene.GetPointLights().size()); // num point lights
        cmd->SetConstantAt(1, (uint32_t)scene.GetSpotLights().size());  // num spot lights
        cmd->SetConstantAt(2, (uint32_t)scene.GetAreaLights().size());  // num area lights
        cmd->SetConstantAt(3, ShadowTintActive(shadows));               // shadow tint maps drawn
        cmd->SetConstantAt(4, m_viewportRT->GetWidth_f());              // framebuffer width
        cmd->SetConstantAt(5, m_viewportRT->GetHeight_f());             // framebuffer height
        cmd->SetConstantAt(6, 1u);                                      // transparent pass
        for (uint32_t i = 0; i < shadowmapCascades; i++)
            cmd->SetConstantAt(i + 8,
                               shadowsAvailable ? shadows.GetCascadeViewZ(i) : 0.0f); // shadowmap cascade distances
        for (uint32_t i = 0; i < shadowmapCascades; i++)
            cmd->SetConstantAt(i + 12,
                               shadowsAvailable ? shadows.GetCascadeTexelSizeWorld(i) : 0.0f); // cascade world-space texel sizes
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

    void LightTransparentPass::Resize(uint32_t width, uint32_t height)
    {
        Init();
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
        m_boundFrames.assign(RHII.GetSwapchainImageCount(), false);
    }

    std::vector<Define> MaterialShadePass::Defines() const
    {
        std::vector<Define> defines = LightingDefines();
        defines.push_back(Define{"PE_OPENPBR_SHADE", "1"});
        if (m_viewportRT && m_viewportRT->GetFormat() == PE_FORMAT_R8G8B8A8_UNORM)
            defines.push_back(Define{"PE_VIEWPORT_RGBA8", "1"});

        return defines;
    }

    std::function<void(PassInfo &)> MaterialShadePass::PipelineBuilder(uint32_t module) const
    {
        return [module, defines = Defines(), source = GetOpenPBRPassSources(GetOpenPBRModule(module)).shade](PassInfo &info)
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
        return {PipelineBuilder(module)};
    }

    void MaterialShadePass::AdoptModule(uint32_t module, const std::vector<std::shared_ptr<PassInfo>> &infos)
    {
        m_modulePassInfos.emplace(module, infos.front());
    }

    void MaterialShadePass::UpdatePassInfo()
    {
        m_moduleGeneration++; // a module build prepared with the old defines is stale
        m_builtDefines = DefinesKey(Defines());
        for (const auto &[module, info] : m_modulePassInfos)
            PipelineBuilder(module)(*info);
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
        if (set->HasBinding(19))
            set->SetImageView(19, m_viewportRT->GetUAV(0));

        set->Update();
    }

    void MaterialShadePass::BindEnvironmentDescriptors(PassInfo &info, uint32_t frame)
    {
        SceneRendererHost &renderer = RequireActiveSceneRendererHost();
        ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
        const bool useShadows = ShadowsActive(shadows);
        const auto &sets = info.GetDescriptors(frame);
        if (sets.size() > 1 && sets[1]) // set 1 is null when the shader declares no shadow bindings
        {
            Descriptor *set = sets[1];
            BindMaterialBuffer(set, 0, useShadows ? shadows.GetUniform(frame) : m_shadowFallbackUniforms[frame]);
            BindShadowViews(set, useShadows ? GetLiveShadowViews(shadows) : m_shadowFallbackViews);

            if (set->HasBinding(2))
                set->SetSampler(2, useShadows ? shadows.GetSampler() : m_shadowFallbackSampler);

            BindVsmDescriptors(set,
                               frame,
                               nullptr,
                               false,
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

    void MaterialShadePass::BindFrame(uint32_t frame)
    {
        if (frame >= m_boundFrames.size())
            return;

        m_boundFrames[frame] = false;
        EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                           m_shadowFallbackTexture,
                                           m_shadowFallbackSampler,
                                           m_shadowFallbackViews,
                                           "MaterialShade");
        EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, "MaterialShade");

        auto *opaque = GetGlobalComponent<LightOpaquePass>();
        Scene *scene = GetActiveScene();
        const bool frameReady = opaque &&
                                frame < opaque->m_uniforms.size() &&
                                frame < m_shadowFallbackUniforms.size();
        const bool uniformsReady = frameReady && opaque->m_uniforms[frame];
        const bool sceneReady = scene && scene->GetBuffer() && scene->GetMaterialByteBuffer();
        if (!uniformsReady || !sceneReady || !TargetsReady())
            return;

        const auto &sky = RequireActiveSceneRendererHost().GetSkyBox();
        if (!sky.GetOpenPBRRadiance() || !sky.GetOpenPBRIrradiance())
            return;

        for (const auto &[module, info] : m_modulePassInfos)
        {
            BindSceneDescriptors(*info, frame);
            BindEnvironmentDescriptors(*info, frame);
        }

        m_boundFrames[frame] = !m_modulePassInfos.empty();
    }

    bool MaterialShadePass::TargetsReady() const
    {
        const auto *thin = GetGlobalComponent<MaterialThinPass>();
        return m_visibility && m_viewportRT && thin && thin->GetBins();
    }

    void MaterialShadePass::UpdateDescriptorSets()
    {
        for (uint32_t i = 0; i < RHII.GetSwapchainImageCount(); ++i)
            BindFrame(i);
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

        ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
        if (ShadowsActive(shadows))
        {
            for (auto *tex : shadows.GetTextures())
                builder.ReadCompute(tex);
        }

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
        if (!scene || !m_visibility || !m_viewportRT || frame >= m_boundFrames.size() || !m_boundFrames[frame])
            return;

        // MaterialThin binned this frame's tiles per module.
        const auto *thin = GetGlobalComponent<MaterialThinPass>();
        if (!thin->BinsReady())
            return;

        SetLightingPushConstants(cmd, m_viewportRT, 0u);
        cmd->SetConstantAt(21, static_cast<uint32_t>(scene->GetVerticesOffset())); // vertices_offset (PE_OPENPBR_SHADE)
        const int envSamples = std::clamp(Settings::Get<SceneSettings>().openpbr_env_samples, 1, 512);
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

    void MaterialShadePass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;
        Init();

        // HDR (viewport format) and the shadow settings change the shader: rebuild (only graphics passes are rebuilt for us).
        if (DefinesKey(Defines()) != m_builtDefines)
        {
            for (const auto &[module, info] : m_modulePassInfos)
                info->DestroyShaders();

            UpdatePassInfo();
        }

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
        m_boundFrames.clear();
    }

    void OpenPBRForwardPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();
        m_viewportRT = rs->GetRenderTarget("viewport");
        m_albedoRT = rs->GetRenderTarget("albedo");
        m_depthStencilRT = rs->GetDepthStencilTarget("depthStencil");
        m_velocityRT = rs->GetRenderTarget("velocity");
        m_transparentDepthRT = rs->GetRenderTarget("transparentDepth");
        m_opaqueDepthRT = rs->GetRenderTarget("opaqueDepth");
        m_boundFrames.assign(RHII.GetSwapchainImageCount(), false);

        // Colours first (viewport, velocity for TAA, transparent depth for DOF, when the targets exist), depth last.
        m_attachments.clear();
        for (Image *image : {m_viewportRT, m_velocityRT, m_transparentDepthRT, m_depthStencilRT})
        {
            if (!image)
                continue;

            Attachment &attachment = m_attachments.emplace_back();
            attachment.image = image;
            attachment.loadOp = image == m_transparentDepthRT ? PE_LOAD_OP_CLEAR : PE_LOAD_OP_LOAD;
        }
    }

    std::vector<Define> OpenPBRForwardPass::Defines() const
    {
        std::vector<Define> defines = LightingDefines();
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

    std::function<void(PassInfo &)> OpenPBRForwardPass::PipelineBuilder(uint32_t module) const
    {
        // The shader's velocity alpha is 1 (overwrite) or 0 (keep what is behind), so the same blend selects.
        std::vector<::PeFormat> colorFormats = {m_viewportRT->GetFormat()};
        if (m_velocityRT)
            colorFormats.push_back(m_velocityRT->GetFormat());

        // The nearest surface wins: reverse-Z depth is larger nearer, and 0 (the clear) means none.
        std::vector<BlendState> blendStates(colorFormats.size(), BlendState::Default);
        if (m_transparentDepthRT)
        {
            colorFormats.push_back(m_transparentDepthRT->GetFormat());
            blendStates.push_back(BlendState(true, PE_BLEND_FACTOR_ONE, PE_BLEND_FACTOR_ONE, PE_BLEND_OP_MAX, PE_BLEND_FACTOR_ONE,
                                             PE_BLEND_FACTOR_ONE, PE_BLEND_OP_MAX, PE_COLOR_COMPONENT_R));
        }

        return [module,
                defines = Defines(),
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
        return m_viewportRT && m_depthStencilRT;
    }

    void OpenPBRForwardPass::DeclareInputs(RGBuilder &builder)
    {
        ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
        if (ShadowsActive(shadows))
        {
            for (auto *tex : shadows.GetTextures())
                builder.Read(tex);
        }

        ReadProbeLighting(builder);
    }

    void OpenPBRForwardPass::ExecutePass(CommandBuffer *cmd)
    {
        Scene *scene = GetActiveScene();
        Camera *camera = scene ? scene->GetActiveCamera() : nullptr;
        const uint32_t frame = RHII.GetFrameIndex();
        const std::vector<Scene::OpenPBRForwardDraw> draws =
            camera && frame < m_boundFrames.size() && m_boundFrames[frame] ? scene->GetOpenPBRForwardDraws(camera->GetPosition())
                                                                           : std::vector<Scene::OpenPBRForwardDraw>{};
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

        SetLightingPushConstants(cmd, m_viewportRT, 1u);
        const int envSamples = std::clamp(Settings::Get<SceneSettings>().openpbr_env_samples, 1, 512);
        cmd->SetConstantAt(21, static_cast<uint32_t>(envSamples));                // env_samples (PE_OPENPBR_FORWARD)
        cmd->SetConstantAt(22, static_cast<uint32_t>(scene->GetMaxJointCount())); // jointsCount
        cmd->SetConstantAt(24, camera->GetProjJitter());                          // projJitter
        cmd->SetConstantAt(26, camera->GetPrevProjJitter());                      // prevProjJitter

        cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), "OpenPBRForwardPass");
        cmd->SetViewport(0.f, 0.f, m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_viewportRT->GetWidth(), m_viewportRT->GetHeight());

        const bool dofDepth = m_transparentDepthRT && ActivePostProcessProfile().dof;
        uint32_t boundModule = UINT32_MAX;
        for (const Scene::OpenPBRForwardDraw &draw : draws)
        {
            if (draw.dofOnly && !dofDepth)
                continue;

            const auto info = m_modulePassInfos.find(draw.module);
            if (info == m_modulePassInfos.end())
                continue;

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

            cmd->SetConstantAt(28, 0u);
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
        m_depthStencilRT = m_transparentDepthRT = m_opaqueDepthRT = nullptr;
    }
} // namespace pe
