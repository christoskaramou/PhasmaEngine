#include "Render/SceneRenderTargets.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/RHI.h"
#include "API/Sampler.h"
#include "API/Swapchain.h"
#include "Project/ProjectSelection.h"
#include "Render/SceneRendererHost.h"
#include "Scene/HingeField.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "gtc/color_space.hpp"

namespace pe
{
    namespace
    {
        uint64_t g_renderTargetGeneration = 0;

        float GetRenderTargetScale(bool useRenderTargetScale)
        {
            const auto &gSettings = Settings::Get<SceneSettings>();
            return useRenderTargetScale ? gSettings.render_scale : 1.f;
        }

        uint32_t GetScaledRenderWidth(bool useRenderTargetScale)
        {
            return ScaledRenderDimension(RHII.GetWidthf(), GetRenderTargetScale(useRenderTargetScale));
        }

        uint32_t GetScaledRenderHeight(bool useRenderTargetScale)
        {
            return ScaledRenderDimension(RHII.GetHeightf(), GetRenderTargetScale(useRenderTargetScale));
        }

        void WarnUnsupportedSceneRTFormat(std::string_view name, const char *settingKey, std::string &lastWarned)
        {
            if (std::string_view(lastWarned) != name)
            {
                PE_WARN("Unsupported %s '%.*s' — using engine default",
                        settingKey,
                        static_cast<int>(name.size()),
                        name.data());
                lastWarned.assign(name);
            }
        }

        constexpr ::PeFormat kDisplayColorFormat = PE_FORMAT_R8G8B8A8_UNORM;

    } // namespace

    bool SceneRequestsHDR()
    {
        const auto &settings = Settings::Get<SceneSettings>();
        const bool traceHDR = IsPathTracing(settings.render_mode) || settings.NeedsProbeTracing();
        return settings.hdr || settings.linear_color || (traceHDR && RHII.GetCaps().rayTracing);
    }

    bool SceneUsesHDR()
    {
        // Scene load can rebuild pass orders before resize. Match the targets Tonemap actually has.
        SceneRendererHost *host = GetActiveSceneRendererHost();
        Image *viewport = host ? host->GetViewportRT() : nullptr;
        if (viewport && RHII.GetSwapchain() && RHII.GetSwapchain()->GetHdrPeakNits() > 0.f)
            return host->GetRenderTarget("hdrDisplay") != host->GetRenderTarget("display");

        return viewport ? viewport->GetFormat() != kDisplayColorFormat : SceneRequestsHDR();
    }

    bool SceneUsesLinearColor()
    {
        return Settings::Get<SceneSettings>().linear_color;
    }

    bool SceneUsesOpenPBR()
    {
        if (!Settings::Get<SceneSettings>().openpbr)
            return false;

        if (SceneUsesMobileProfile())
        {
            static bool warnedAndroid = false;
            if (!warnedAndroid)
                PE_WARN("openpbr: the visibility-buffer path is desktop-only; Android renders the legacy material path");
            warnedAndroid = true;

            return false;
        }

        const auto &f = RHII.GetGpuFeatureSupport();
        const bool ok = f.fragmentBarycentric && f.computeDerivativeQuads && RHII.GetGpuLimits().maxColorAttachments >= 7;

        static bool warned = false;
        if (!ok && !warned)
            PE_WARN("openpbr: this GPU lacks fragment barycentrics or compute quad derivatives; using the legacy material path");
        warned = warned || !ok;

        return ok;
    }

    bool SceneUsesOpenPBRDebug()
    {
        return SceneUsesOpenPBR() && Settings::Get<SceneSettings>().openpbr_debug;
    }

    bool SceneUsesClusterVisBuffer()
    {
        if (SceneUsesMobileProfile() || SceneUsesWebProfile() || !Settings::Get<SceneSettings>().cluster_geometry)
            return false;

        const auto &f = RHII.GetGpuFeatureSupport();
        return f.fragmentBarycentric && RHII.GetGpuLimits().maxColorAttachments >= 7;
    }

    bool SceneUsesClusterDirectShading()
    {
        if (!SceneUsesClusterVisBuffer())
            return false;

        const auto &gs = Settings::Get<SceneSettings>();
        if (!gs.cluster_direct_shading || gs.cluster_debug_mode != 0)
            return false;

        if (SceneUsesOpenPBRDebug())
            return false;

        return true;
    }

    static const char *VsmAtlasLimit(uint32_t size, uint32_t limit, ::PeFormat depth, uint64_t used, uint64_t budget)
    {
        if (limit && size > limit)
            return "virtual shadow atlas exceeds maximum texture dimension";

        if (!PeFormatIsDepthOnly(depth) && !PeFormatIsDepthAndStencil(depth))
            return "virtual shadow atlas requires a depth format";

        const uint64_t bytes = depth == PE_FORMAT_D16_UNORM ? 2 : depth == PE_FORMAT_D32_SFLOAT_S8_UINT ? 8
                                                                                                        : 4;
        const uint64_t atlases = 2 * bytes * size * size;
        if (budget && (used >= budget || budget - used < atlases))
            return "insufficient GPU memory for both virtual shadow atlases";

        return nullptr;
    }

    // Check before lazy allocation, including after retirement. Do not count resident atlases against themselves.
    static const char *g_vsmAtlasLimit = nullptr;

    static const char *VsmSceneLimit();

    bool PrepareVirtualShadowMaps(uint32_t atlasSize, bool resident)
    {
        g_vsmAtlasLimit = nullptr;
        if (VsmSceneLimit())
            return false;

        if (resident)
            return true;

        const auto memory = RHII.GetGpuMemorySnapshot().vram;
        const auto limit = RHII.GetGpuLimits().maxTextureDimension2D;
        g_vsmAtlasLimit = VsmAtlasLimit(atlasSize, limit, RHII.GetDepthFormat(), memory.used, memory.budget);
        return !g_vsmAtlasLimit;
    }

    bool SceneUsesVirtualShadowMaps()
    {
        return VirtualShadowMapsOffReason() == nullptr;
    }

    const char *VirtualShadowMapsOffReason()
    {
        if (const char *limit = VsmSceneLimit())
            return limit;

        return g_vsmAtlasLimit;
    }

    static const char *VsmSceneLimit()
    {
        const auto &gs = Settings::Get<SceneSettings>();
        if (!gs.shadows)
            return "shadows are off";

        if (!gs.virtual_shadow_maps)
            return "the virtual_shadow_maps setting is off";

        if (!gs.reverse_depth)
            return "reverse depth is off";

        if (gs.shadow_fixed_bounds && gs.shadow_bounds_radius > 0.0f)
            return "fixed shadow bounds are set";

        if (SceneUsesWebProfile())
            return "the web profile has none";

        // ponytail: VSM marks pages from opaque+AlphaCut reverse-Z depth and draws regular + cluster + voxel
        // depth casters, MaterialX generated-mask casters through their mask modules (VirtualShadowMapPass
        // m_masks). Transparent receivers (OpenPBR forward, LightTransparentPass incl. transparent arena voxels)
        // sample VSM with its coarser-level fallback. Tint casters keep ShadowPass: VSM has no RGB tint
        // pages for the ShadowTint maps (upgrade: a tint atlas beside the depth atlas), nor hinge casters.
        Scene *activeScene = GetActiveScene();
        const HingeField *hinges = activeScene ? activeScene->GetHingeField() : nullptr;
        if (hinges && hinges->Ready() && hinges->CastsShadows())
            return "a hinge field casts shadows";

        if (activeScene && activeScene->HasShadowTintCasters())
            return "a shadow caster requires RGB tint";

        return nullptr;
    }

    bool SceneUsesVisibilityBuffer()
    {
        return SceneUsesOpenPBR() || SceneUsesClusterVisBuffer();
    }

    bool SceneUsesWebProfile()
    {
        return RHII.GetCaps().maxBindlessTextures == 0;
    }

    bool SceneUsesMobileProfile()
    {
#if defined(PE_ANDROID)
        return true;
#else
        static const bool bake = []()
        {
            const bool on = ReadRuntimeBakeAndroidShaders();
            if (on)
                PE_INFO("[Runtime] bake_android_shaders: rendering with the Android profile");

            return on;
        }();
        return bake;
#endif
    }

    // Core WebGPU's storage texture formats (spec section 26.1.1); the rest need "texture-formats-tier1".
    static bool IsWebGpuStorageFormat(::PeFormat format)
    {
        switch (format)
        {
        case PE_FORMAT_R8G8B8A8_UNORM:
        case PE_FORMAT_R8G8B8A8_SNORM:
        case PE_FORMAT_R8G8B8A8_UINT:
        case PE_FORMAT_R8G8B8A8_SINT:
        case PE_FORMAT_R16G16B16A16_UINT:
        case PE_FORMAT_R16G16B16A16_SINT:
        case PE_FORMAT_R16G16B16A16_SFLOAT:
        case PE_FORMAT_R32_UINT:
        case PE_FORMAT_R32_SINT:
        case PE_FORMAT_R32_SFLOAT:
        case PE_FORMAT_R32G32_UINT:
        case PE_FORMAT_R32G32_SINT:
        case PE_FORMAT_R32G32_SFLOAT:
        case PE_FORMAT_R32G32B32A32_UINT:
        case PE_FORMAT_R32G32B32A32_SINT:
        case PE_FORMAT_R32G32B32A32_SFLOAT:
            return true;
        default:
            return false;
        }
    }

    void ApplyWebProfileSettings()
    {
        if (!SceneUsesWebProfile())
            return;

        // Each of these emits draws per cluster or batch, not per mesh (WebGPU RHI spec decision 9).
        auto &settings = Settings::Get<SceneSettings>();
        settings.occlusion_culling = false;
        settings.cluster_geometry = false;
        settings.skinned_instancing = false;

        // LightingPS samples 10 textures (9 and the baked GI atlas) plus a shadow and a tint map per cascade (spec decision 10).
        const uint32_t sampled = RHII.GetGpuLimits().maxSampledTexturesPerShaderStage;
        const uint32_t cascades = sampled > 12 ? (sampled - 10) / 2 : 1;
        // Lighting.hlsl's web variant declares a depth and a tint map binding for up to 4 cascades.
        const uint32_t maxCascades = std::min(cascades, kWebMaxShadowCascades);
        settings.num_cascades = std::clamp(settings.num_cascades, 1u, maxCascades);

        // The browser has LightingPS only for the listed sizes. Take the largest that is not above the requested one,
        // so snapping never costs more memory.
        uint32_t shadowMapSize = kWebShadowMapSizes.front();
        for (uint32_t size : kWebShadowMapSizes)
        {
            if (size <= settings.shadow_map_size)
                shadowMapSize = size;
        }

        settings.shadow_map_size = shadowMapSize;
    }

    vec3 SceneColor(const vec3 &srgb)
    {
        if (!SceneUsesLinearColor())
            return srgb;
        const float peak = std::max({srgb.r, srgb.g, srgb.b, 1.0f});
        return glm::convertSRGBToLinear(srgb / peak) * peak;
    }

    uint32_t SceneColorPacked(uint32_t rgba8)
    {
        if (!SceneUsesLinearColor())
            return rgba8;
        // Packed as UnpackColorRGBA reads it: red in the high byte, alpha in the low byte.
        const vec3 c = SceneColor(vec3((rgba8 >> 24) & 0xFF, (rgba8 >> 16) & 0xFF, (rgba8 >> 8) & 0xFF) / 255.0f);
        const auto byte = [](float v)
        { return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
        return (byte(c.r) << 24) | (byte(c.g) << 16) | (byte(c.b) << 8) | (rgba8 & 0xFFu);
    }

    // The MaterialX forward pass's surface depth (reverse-Z, MAX-blended; 0 = none) where a transparent surface hides
    // what is behind it, and the scene depth as it was before that pass. The pass writes depth for its own nearest
    // surface test, faint panes included, so depth of field reads the copy with this. R16F blends on every device.
    static void CreateTransparentDepthTarget(SceneRenderTargetMap &renderTargets)
    {
        CreateSceneDepthStencilTarget(renderTargets, "opaqueDepth", RHII.GetDepthFormat());

        // Rendered, cleared and sampled only; r16float is not a core WebGPU storage format.
        CreateSceneRenderTarget(renderTargets,
                                "transparentDepth",
                                PE_FORMAT_R16_SFLOAT,
                                PE_IMAGE_USAGE_TRANSFER_DST,
                                true,
                                false,
                                Color::Black,
                                false);
    }

    bool SceneNeedsVelocityRT(bool hasRayTracingGeometry)
    {
        const auto &pp = ActivePostProcessProfile();
        const auto &gs = Settings::Get<SceneSettings>();
        hasRayTracingGeometry = hasRayTracingGeometry && RHII.GetCaps().rayTracing;
        const bool renderRaster = !IsFullRayTracing(gs.render_mode) || !hasRayTracingGeometry;
        // GI's screen probes and reflections reproject their histories with it, as Lumen does.
        const bool giHistories = gs.NeedsProbeTracing() && hasRayTracingGeometry && renderRaster;
        return pp.taa || giHistories || pp.motion_blur;
    }

    static ::PeFormat SceneNormalRTFormat()
    {
        const std::string_view name = Settings::Get<SceneSettings>().normal_format;
        if (name.empty() || name == "rgba16f")
            return PE_FORMAT_R16G16B16A16_SFLOAT;
        if (name == "rgba32f")
            return PE_FORMAT_R32G32B32A32_SFLOAT;

        static std::string lastWarned;
        WarnUnsupportedSceneRTFormat(name, "normal_format", lastWarned);
        return PE_FORMAT_R16G16B16A16_SFLOAT;
    }

    static ::PeFormat SceneVelocityRTFormat()
    {
        const std::string_view name = Settings::Get<SceneSettings>().velocity_format;
        if (name.empty() || name == "rg16f")
            return PE_FORMAT_R16G16_SFLOAT;
        if (name == "rgba16f")
            return PE_FORMAT_R16G16B16A16_SFLOAT;
        if (name == "rgba32f")
            return PE_FORMAT_R32G32B32A32_SFLOAT;

        static std::string lastWarned;
        WarnUnsupportedSceneRTFormat(name, "velocity_format", lastWarned);
        return PE_FORMAT_R16G16_SFLOAT;
    }

    // Full RT writes directly into the consumer target. Keep the same allocation across mode and TLAS changes;
    // non-RT devices (notably WebGPU without texture-formats-tier1) still need only attachment and sampled usage.
    static void CreateVelocityRT(SceneRenderTargetMap &renderTargets, ::PeFormat format)
    {
        CreateSceneRenderTarget(renderTargets,
                                "velocity",
                                format,
                                PE_IMAGE_USAGE_NONE,
                                true,
                                false,
                                Color::Transparent,
                                RHII.GetCaps().rayTracing && !SceneUsesWebProfile());
    }

    void DestroySceneRenderTargets(SceneRenderTargetMap &renderTargets, SceneRenderTargetMap &depthStencilTargets)
    {
        for (auto &rt : renderTargets)
            Image::Destroy(rt.second);
        renderTargets.clear();

        for (auto &rt : depthStencilTargets)
            Image::Destroy(rt.second);
        depthStencilTargets.clear();
        g_renderTargetGeneration++;
    }

    uint64_t GetSceneRenderTargetGeneration()
    {
        return g_renderTargetGeneration;
    }

    Image *CreateSceneRenderTarget(SceneRenderTargetMap &renderTargets,
                                   const std::string &name,
                                   ::PeFormat format,
                                   PeImageUsageFlags usage,
                                   bool useRenderTargetScale,
                                   bool useMips,
                                   vec4 clearColor,
                                   bool storage)
    {
        if (auto existing = renderTargets.find(StringHash(name)); existing != renderTargets.end())
            return existing->second;

        auto &gSettings = Settings::Get<SceneSettings>();

        uint32_t width = GetScaledRenderWidth(useRenderTargetScale);
        uint32_t height = GetScaledRenderHeight(useRenderTargetScale);
        if (useRenderTargetScale)
        {
            if (Image *ref = GetSceneRenderTarget(renderTargets, "viewport"))
            {
                width = ref->GetWidth();
                height = ref->GetHeight();
            }
        }

        ImageDesc desc{};
        desc.format = format;
        desc.width = width;
        desc.height = height;
        // TRANSFER_SRC: every scene target can be read back (MCP capture_image_resource, pool tests) on Vulkan too.
        desc.usage = usage | PE_IMAGE_USAGE_COLOR_ATTACHMENT | PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_TRANSFER_SRC |
                     PE_IMAGE_USAGE_TRANSFER_DST;
        // Under the web profile a target asks for storage only in a format WebGPU allows it for, and gets no UAV
        // otherwise: a pass that writes one there must pick such a format (SSAOPass uses r32f).
        if (storage && (!SceneUsesWebProfile() || IsWebGpuStorageFormat(format)))
            desc.usage |= PE_IMAGE_USAGE_STORAGE;

        if (useMips)
            desc.mipLevels = static_cast<uint32_t>(std::floor(std::log2(width > height ? width : height))) + 1;
        desc.clearColor = clearColor;
        desc.name = name;
        Image *rt = Image::Create(desc);
        rt->SetClearColor(clearColor);

        rt->CreateRTV();
        rt->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
        if (desc.usage & PE_IMAGE_USAGE_STORAGE)
            rt->CreateUAV(PE_IMAGE_VIEW_TYPE_2D, 0);

        SamplerDesc samplerInfo = Sampler::CreateInfoInit();
        samplerInfo.anisotropyEnable = false;
        Sampler *sampler = Sampler::Create(samplerInfo, name + "_sampler");
        rt->SetSampler(sampler);

        gSettings.rendering_images.push_back(rt);
        renderTargets[StringHash(name)] = rt;

        return rt;
    }

    Image *CreateScreenshotTarget(SceneRenderTargetMap &renderTargets)
    {
        return CreateSceneRenderTarget(renderTargets,
                                       "screenshot",
                                       kDisplayColorFormat,
                                       PE_IMAGE_USAGE_TRANSFER_SRC | PE_IMAGE_USAGE_TRANSFER_DST,
                                       false);
    }

    Image *CreateSceneDepthStencilTarget(SceneRenderTargetMap &depthStencilTargets,
                                         const std::string &name,
                                         ::PeFormat format,
                                         PeImageUsageFlags usage,
                                         bool useRenderTargetScale,
                                         float clearDepth,
                                         uint32_t clearStencil)
    {
        if (Image *existing = GetSceneRenderTarget(depthStencilTargets, name))
            return existing;

        auto &gSettings = Settings::Get<SceneSettings>();

        uint32_t width = GetScaledRenderWidth(useRenderTargetScale);
        uint32_t height = GetScaledRenderHeight(useRenderTargetScale);
        if (useRenderTargetScale)
        {
            Image *ref = GetSceneRenderTarget(depthStencilTargets, "depthStencil");
            if (!ref)
                ref = GetSceneRenderTarget(depthStencilTargets, "viewport");

            if (ref)
            {
                width = ref->GetWidth();
                height = ref->GetHeight();
            }
        }

        ImageDesc desc{};
        desc.width = width;
        desc.height = height;
        desc.usage = usage | PE_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT | PE_IMAGE_USAGE_SAMPLED |
                     PE_IMAGE_USAGE_TRANSFER_DST;
        desc.format = format;
        desc.clearColor = vec4(clearDepth, static_cast<float>(clearStencil), 0.f, 0.f);
        desc.name = name;
        Image *depth = Image::Create(desc);
        depth->SetClearColor(desc.clearColor);

        depth->CreateRTV();
        depth->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);

        SamplerDesc samplerInfo = Sampler::CreateInfoInit();
        samplerInfo.addressModeU = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeV = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeW = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.anisotropyEnable = false;
        samplerInfo.borderColor = PE_SAMPLER_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        Sampler *sampler = Sampler::Create(samplerInfo, name + "_sampler");
        depth->SetSampler(sampler);

        gSettings.rendering_images.push_back(depth);
        depthStencilTargets[StringHash(name)] = depth;

        return depth;
    }

    Image *GetSceneRenderTarget(const SceneRenderTargetMap &renderTargets, const std::string &name)
    {
        return GetSceneRenderTarget(renderTargets, StringHash(name));
    }

    Image *GetSceneRenderTarget(const SceneRenderTargetMap &renderTargets, size_t hash)
    {
        auto it = renderTargets.find(hash);
        // Without HDR the scene resolves straight into display, so passes that write "hdrDisplay"
        // (TAA, upsample, bloom, DOF, motion blur) get display and keep their LDR behaviour.
        if (it == renderTargets.end() && hash == static_cast<size_t>(StringHash("hdrDisplay")))
            it = renderTargets.find(StringHash("display"));
        return it != renderTargets.end() ? it->second : nullptr;
    }

    bool DestroySceneRenderTarget(SceneRenderTargetMap &renderTargets, const std::string &name)
    {
        auto it = renderTargets.find(StringHash(name));
        if (it == renderTargets.end())
            return false;

        DestroySceneRenderTarget(it->second);
        renderTargets.erase(it);
        return true;
    }

    void DestroySceneRenderTarget(Image *&image)
    {
        if (!image)
            return;
        auto &renderingImages = Settings::Get<SceneSettings>().rendering_images;
        renderingImages.erase(std::remove(renderingImages.begin(), renderingImages.end(), image), renderingImages.end());
        CommandBuffer::ClearFramebufferCache();
        Image::Destroy(image);
        g_renderTargetGeneration++;
    }

    Image *CreateSceneFSSampledImage(const std::string &name, Image *source)
    {
        PE_ASSERT(source, "Full-screen sampling requires a source image");
        ImageDesc desc{};
        desc.format = source->GetFormat();
        desc.width = source->GetWidth();
        desc.height = source->GetHeight();
        desc.usage = PE_IMAGE_USAGE_TRANSFER_DST | PE_IMAGE_USAGE_SAMPLED;
        desc.name = name;
        Image *sampledImage = Image::Create(desc);

        sampledImage->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);

        SamplerDesc samplerInfo = Sampler::CreateInfoInit();
        Sampler *sampler = Sampler::Create(samplerInfo, name + "_sampler");
        sampledImage->SetSampler(sampler);

        return sampledImage;
    }

    SceneRenderTargets CreateDefaultSceneRenderTargets(SceneRenderTargetMap &renderTargets,
                                                       SceneRenderTargetMap &depthStencilTargets,
                                                       bool hasRayTracingGeometry)
    {
        CommandBuffer::ClearFramebufferCache();

        const bool hdrOutput = RHII.GetSwapchain() && RHII.GetSwapchain()->GetHdrPeakNits() > 0.f;
        const auto displayFormat = hdrOutput ? PE_FORMAT_R16G16B16A16_SFLOAT : kDisplayColorFormat;

        // GUI may already reference the display this frame when a scene setting changes HDR.
        Image *display = GetSceneRenderTarget(renderTargets, "display");
        if (display && display->GetWidth() == RHII.GetWidth() &&
            display->GetHeight() == RHII.GetHeight() && display->GetFormat() == displayFormat)
            renderTargets.erase(StringHash("display"));
        else
            display = nullptr;
        DestroySceneRenderTargets(renderTargets, depthStencilTargets);
        Settings::Get<SceneSettings>().rendering_images.clear();
        if (display)
        {
            renderTargets[StringHash("display")] = display;
            Settings::Get<SceneSettings>().rendering_images.push_back(display);
        }

        SceneRenderTargets targets{};
        const ::PeFormat sceneColorFormat = SceneRequestsHDR() ? PE_FORMAT_R16G16B16A16_SFLOAT : displayFormat;
        targets.depthStencil =
            CreateSceneDepthStencilTarget(depthStencilTargets,
                                          "depthStencil",
                                          RHII.GetDepthFormat(),
                                          PE_IMAGE_USAGE_TRANSFER_SRC | PE_IMAGE_USAGE_TRANSFER_DST);
        targets.viewport =
            CreateSceneRenderTarget(renderTargets, "viewport", sceneColorFormat, PE_IMAGE_USAGE_TRANSFER_SRC | PE_IMAGE_USAGE_TRANSFER_DST);
        if (SceneRequestsHDR())
            CreateSceneRenderTarget(renderTargets, "hdrDisplay", sceneColorFormat,
                                    PE_IMAGE_USAGE_TRANSFER_SRC | PE_IMAGE_USAGE_TRANSFER_DST, false);
        targets.display = CreateSceneRenderTarget(renderTargets,
                                                  "display",
                                                  displayFormat,
                                                  PE_IMAGE_USAGE_TRANSFER_SRC | PE_IMAGE_USAGE_TRANSFER_DST,
                                                  false);
        CreateSceneRenderTarget(renderTargets, "normal", SceneNormalRTFormat());
        CreateSceneRenderTarget(renderTargets, "albedo", kDisplayColorFormat);
        CreateSceneRenderTarget(renderTargets, "srm", kDisplayColorFormat);
        if (SceneNeedsVelocityRT(hasRayTracingGeometry))
            CreateVelocityRT(renderTargets, SceneVelocityRTFormat());
        CreateSceneRenderTarget(renderTargets, "emissive", sceneColorFormat);

        // Rendered and sampled only; r8unorm, like rg16float, is not a core WebGPU storage format.
        CreateSceneRenderTarget(renderTargets,
                                "transparency",
                                PE_FORMAT_R8_UNORM,
                                PE_IMAGE_USAGE_NONE,
                                true,
                                false,
                                Color::Black,
                                false);

        if (SceneUsesVisibilityBuffer())
            CreateSceneRenderTarget(renderTargets, "visibility", PE_FORMAT_R32G32B32A32_UINT);
        if (SceneUsesOpenPBR())
            CreateTransparentDepthTarget(renderTargets);
        if (SceneUsesOpenPBRDebug())
            CreateSceneRenderTarget(renderTargets, "visibility_debug", PE_FORMAT_R8G8B8A8_UNORM, PE_IMAGE_USAGE_TRANSFER_SRC);

        return targets;
    }

    bool SyncOptionalSceneRenderTargets(SceneRenderTargetMap &renderTargets, bool hasRayTracingGeometry)
    {
        const bool needVelocity = SceneNeedsVelocityRT(hasRayTracingGeometry);
        const ::PeFormat velocityFormat = SceneVelocityRTFormat();
        Image *velocity = GetSceneRenderTarget(renderTargets, "velocity");
        const ::PeFormat normalFormat = SceneNormalRTFormat();
        Image *normal = GetSceneRenderTarget(renderTargets, "normal");
        Image *visibility = GetSceneRenderTarget(renderTargets, "visibility");
        Image *transparentDepth = GetSceneRenderTarget(renderTargets, "transparentDepth");
        Image *visibilityDebug = GetSceneRenderTarget(renderTargets, "visibility_debug");
        const bool velocityChanged = needVelocity ? !velocity || velocity->GetFormat() != velocityFormat : velocity != nullptr;
        const bool normalChanged = !normal || normal->GetFormat() != normalFormat;
        const bool visibilityChanged = SceneUsesVisibilityBuffer() != (visibility != nullptr);
        const bool transparentDepthChanged = SceneUsesOpenPBR() != (transparentDepth != nullptr);
        const Scene *scene = GetActiveScene();
        const bool weighted = scene && !SceneUsesWebProfile() && scene->NeedsWeightedBlend();
        const bool weightedChanged = weighted != (GetSceneRenderTarget(renderTargets, "weightedColor") != nullptr);
        const bool forward = scene && SceneUsesOpenPBR() && !scene->GetOpenPBRForwardModules().empty();
        const bool raster = Settings::Get<SceneSettings>().render_mode == RenderMode::Raster;
        const bool layers = scene && (scene->HasTransmissionMeshes() || (forward && scene->HasMultiplePanes()));
        const bool transmission = layers && raster && !SceneUsesWebProfile() && !scene->HasTransparentArenaVoxels();
        const bool transmissionChanged = transmission != (GetSceneRenderTarget(renderTargets, "transmissionColor") != nullptr);
        const bool visibilityDebugChanged = SceneUsesOpenPBRDebug() != (visibilityDebug != nullptr);
        const bool panesChanged = weightedChanged || transmissionChanged || transparentDepthChanged;
        const bool visibilityTargetsChanged = visibilityChanged || visibilityDebugChanged;
        if (!panesChanged && !velocityChanged && !normalChanged && !visibilityTargetsChanged)
            return false;

        RHII.WaitDeviceIdle();

        if (velocityChanged)
        {
            if (velocity)
                DestroySceneRenderTarget(renderTargets, "velocity");
            if (needVelocity)
                CreateVelocityRT(renderTargets, velocityFormat);
        }

        if (normalChanged)
        {
            if (normal)
                DestroySceneRenderTarget(renderTargets, "normal");
            CreateSceneRenderTarget(renderTargets, "normal", normalFormat);
        }

        if (visibilityChanged)
        {
            if (visibility)
                DestroySceneRenderTarget(renderTargets, "visibility");
            else
                CreateSceneRenderTarget(renderTargets, "visibility", PE_FORMAT_R32G32B32A32_UINT);
        }

        if (weightedChanged)
        {
            for (const char *name : {"weightedColor", "weightedEmission"})
            {
                if (weighted)
                {
                    CreateSceneRenderTarget(renderTargets, name, PE_FORMAT_R16G16B16A16_SFLOAT,
                                            PE_IMAGE_USAGE_TRANSFER_DST, true, false, vec4(0.f), false);
                }
                else
                {
                    DestroySceneRenderTarget(renderTargets, name);
                }
            }
        }

        if (transmissionChanged)
        {
            if (transmission)
            {
                const auto format = GetSceneRenderTarget(renderTargets, "viewport")->GetFormat();
                CreateSceneRenderTarget(renderTargets, "transmissionColor", format,
                                        PE_IMAGE_USAGE_TRANSFER_DST, true, false, Color::Black, false);
                CreateSceneDepthStencilTarget(renderTargets, "transmissionDepth", RHII.GetDepthFormat());
            }
            else
            {
                DestroySceneRenderTarget(renderTargets, "transmissionColor");
                DestroySceneRenderTarget(renderTargets, "transmissionDepth");
            }
        }

        if (transparentDepthChanged)
        {
            if (transparentDepth)
            {
                DestroySceneRenderTarget(renderTargets, "transparentDepth");
                DestroySceneRenderTarget(renderTargets, "opaqueDepth");
            }
            else
            {
                CreateTransparentDepthTarget(renderTargets);
            }
        }

        if (visibilityDebugChanged)
        {
            if (visibilityDebug)
                DestroySceneRenderTarget(renderTargets, "visibility_debug");
            else
                CreateSceneRenderTarget(renderTargets, "visibility_debug", PE_FORMAT_R8G8B8A8_UNORM, PE_IMAGE_USAGE_TRANSFER_SRC);
        }

        return true;
    }

    void BlitSceneImageToSwapchain(CommandBuffer *cmd, Image *src, uint32_t imageIndex)
    {
        Image *swapchainImage = RHII.GetSwapchain()->GetImage(imageIndex);

        ImageBlit region{};
        region.srcOffsets[1] = {static_cast<int32_t>(src->GetWidth()), static_cast<int32_t>(src->GetHeight()), 1};
        region.srcSubresource.aspectMask = PE_IMAGE_ASPECT_COLOR;
        region.srcSubresource.layerCount = 1;
        region.dstOffsets[1] = {static_cast<int32_t>(swapchainImage->GetWidth()), static_cast<int32_t>(swapchainImage->GetHeight()), 1};
        region.dstSubresource.aspectMask = PE_IMAGE_ASPECT_COLOR;
        region.dstSubresource.layerCount = 1;

        ImageBarrierInfo barrier{};
        barrier.image = swapchainImage;
        barrier.layout = PE_IMAGE_LAYOUT_PRESENT_SRC;
        barrier.stageFlags = PE_STAGE_ALL_COMMANDS;
        barrier.accessMask = PE_ACCESS_NONE;

        const PeFilter filter = src->GetWidth() == swapchainImage->GetWidth() && src->GetHeight() == swapchainImage->GetHeight()
                                    ? PE_FILTER_NEAREST
                                    : PE_FILTER_LINEAR;
        cmd->BlitImage(src, swapchainImage, region, filter);
        cmd->ImageBarrier(barrier);
    }
} // namespace pe
