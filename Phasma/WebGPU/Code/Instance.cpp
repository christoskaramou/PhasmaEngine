#include "Instance.h"
#include "Adapter.h"
#include "Device.h"
#include "Surface.h"
#include "Utils.h"
#include "WGPULimits.h"
#include "API/GraphicsApiSelection.h"
#include "API/RHI.h"
#include "API/Vulkan/VulkanRhiImpl.h"

#if defined(PE_WIN32)
#include "API/DX12/Dx12RhiImpl.h"
#endif

namespace
{
    static std::once_flag s_rhiBootstrapOnce;
    static SDL_Window *s_standaloneWindow = nullptr;
    static std::atomic<int> s_standaloneRefCount{0};
    static bool s_standaloneBootstrapped = false;

    static vk::PhysicalDevice GetVulkanGpu(pe::RHI &rhi)
    {
        if (rhi.GetApi() != PE_GRAPHICS_API_VULKAN)
            return {};
        auto *impl = static_cast<pe::VulkanRhiImpl *>(rhi.GetImpl());
        return impl ? impl->m_gpu : vk::PhysicalDevice{};
    }

    static bool EnsureRhiInitialized()
    {
        pe::RHI &rhi = pe::GetRHI();
        if (rhi.GetImpl())
            return true; // Already initialized by the embedding app/test.

        bool ok = false;
        std::call_once(s_rhiBootstrapOnce, [&ok, &rhi]()
                       {
            try
            {
                pe::Log::Init();

                const pe::GraphicsApiSelection apiSel = pe::ResolveGraphicsApi(0, nullptr);
                if (!apiSel.Succeeded())
                {
                    pe::Log::Error(std::string("[WebGPU] Standalone RHI bootstrap failed: ") + apiSel.error);
                    return;
                }

                if (!SDL_WasInit(SDL_INIT_VIDEO))
                {
                    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) < 0)
                        return;
                }

                uint32_t windowFlags = SDL_WINDOW_HIDDEN;
                if (apiSel.api == PE_GRAPHICS_API_VULKAN)
                    windowFlags |= SDL_WINDOW_VULKAN;

                s_standaloneWindow =
                    SDL_CreateWindow("Phasma WebGPU", 0, 0, 64, 64, windowFlags);
                if (!s_standaloneWindow)
                    return;

                pe::EventSystem::Init();
                rhi.Init(s_standaloneWindow, apiSel.api);
                s_standaloneBootstrapped = true;
                ok = true;
            }
            catch (const std::exception &e)
            {
                pe::Log::Error(std::string("[WebGPU] Standalone RHI bootstrap failed: ") + e.what());
            }
            catch (...)
            {
                pe::Log::Error("[WebGPU] Standalone RHI bootstrap failed with an unknown exception");
            } });

        if (!ok && s_standaloneBootstrapped)
            ok = true;

        return ok;
    }

    static void ShutdownStandaloneRhi()
    {
        if (!s_standaloneBootstrapped)
            return;

        pe::GetRHI().WaitDeviceIdle();
        pe::GetRHI().Destroy();

        if (s_standaloneWindow)
        {
            SDL_DestroyWindow(s_standaloneWindow);
            s_standaloneWindow = nullptr;
        }
        SDL_Quit();
        s_standaloneBootstrapped = false;
    }

    const char *VendorIdToString(uint32_t vendorID)
    {
        switch (vendorID)
        {
        case 0x1002:
            return "amd";
        case 0x10DE:
            return "nvidia";
        case 0x8086:
            return "intel";
        case 0x13B5:
            return "arm";
        case 0x5143:
            return "qualcomm";
        case 0x1010:
            return "imgtec";
        case 0x106B:
            return "apple";
        case 0x14E4:
            return "broadcom";
        default:
            return "";
        }
    }

    WGPUAdapterType PeAdapterTypeToWebGPU(pe::GpuAdapterType t)
    {
        switch (t)
        {
        case pe::GpuAdapterType::IntegratedGpu:
            return WGPUAdapterType_IntegratedGPU;
        case pe::GpuAdapterType::DiscreteGpu:
            return WGPUAdapterType_DiscreteGPU;
        case pe::GpuAdapterType::Cpu:
            return WGPUAdapterType_CPU;
        default:
            return WGPUAdapterType_Unknown;
        }
    }

    WGPUBackendType PeApiToWebGPUBackend(PeGraphicsApi api)
    {
        switch (api)
        {
        case PE_GRAPHICS_API_DX12:
            return WGPUBackendType_D3D12;
        case PE_GRAPHICS_API_VULKAN:
        default:
            return WGPUBackendType_Vulkan;
        }
    }

    const char *PeApiDriverDescription(PeGraphicsApi api)
    {
        switch (api)
        {
        case PE_GRAPHICS_API_DX12:
            return "D3D12";
        case PE_GRAPHICS_API_VULKAN:
        default:
            return "Vulkan";
        }
    }

    static constexpr size_t kTimedWaitAnyMaxCount = 64;

    static constexpr WGPUInstanceFeatureName kSupportedInstanceFeatures[] = {
        WGPUInstanceFeatureName_TimedWaitAny,
        WGPUInstanceFeatureName_ShaderSourceSPIRV,
    };

    static constexpr WGPUWGSLLanguageFeatureName kSupportedWGSLLanguageFeatures[] = {
        WGPUWGSLLanguageFeatureName_ReadonlyAndReadwriteStorageTextures,
        WGPUWGSLLanguageFeatureName_Packed4x8IntegerDotProduct,
        WGPUWGSLLanguageFeatureName_UnrestrictedPointerParameters,
        WGPUWGSLLanguageFeatureName_PointerCompositeAccess,
        WGPUWGSLLanguageFeatureName_UniformBufferStandardLayout,
        WGPUWGSLLanguageFeatureName_SubgroupId,
        WGPUWGSLLanguageFeatureName_TextureAndSamplerLet,
        WGPUWGSLLanguageFeatureName_SubgroupUniformity,
        WGPUWGSLLanguageFeatureName_TextureFormatsTier1,
        WGPUWGSLLanguageFeatureName_LinearIndexing,
        WGPUWGSLLanguageFeatureName_ImmediateAddressSpace,
        WGPUWGSLLanguageFeatureName_BufferView,
        WGPUWGSLLanguageFeatureName_SwizzleAssignment,
        WGPUWGSLLanguageFeatureName_FragmentDepth,
    };

#if defined(PE_WIN32)
    WGPUSurface CreateWindowsHwndSurface(pe::RHI *rhi, WGPUSurfaceDescriptor const *descriptor)
    {
        const WGPUSurfaceSourceWindowsHWND *winSrc = nullptr;
        int sourceCount = 0;

        for (const WGPUChainedStruct *chain = descriptor->nextInChain;
             chain != nullptr;
             chain = chain->next)
        {
            if (chain->sType == WGPUSType_SurfaceSourceWindowsHWND)
            {
                ++sourceCount;
                if (sourceCount > 1)
                {
                    PE_WARN("[WebGPU] wgpuInstanceCreateSurface: duplicate surface source in nextInChain");
                    return nullptr;
                }
                winSrc = reinterpret_cast<const WGPUSurfaceSourceWindowsHWND *>(chain);
            }
            else
            {
                PE_WARN("[WebGPU] wgpuInstanceCreateSurface: unsupported surface source sType 0x%x",
                        static_cast<unsigned>(chain->sType));
                return nullptr;
            }
        }

        if (!winSrc || !winSrc->hwnd)
        {
            PE_WARN("[WebGPU] wgpuInstanceCreateSurface: WGPUSurfaceSourceWindowsHWND.hwnd is null");
            return nullptr;
        }

        HWND hwnd = static_cast<HWND>(winSrc->hwnd);
        if (!::IsWindow(hwnd))
        {
            PE_WARN("[WebGPU] wgpuInstanceCreateSurface: WGPUSurfaceSourceWindowsHWND.hwnd is not a valid window");
            return nullptr;
        }

        if (!SDL_WasInit(SDL_INIT_VIDEO))
        {
            if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) < 0)
            {
                PE_WARN("[WebGPU] wgpuInstanceCreateSurface: SDL_Init failed: %s", SDL_GetError());
                return nullptr;
            }
        }

        bool restoredVulkanHint = false;
        bool hadPreviousVulkanHint = false;
        std::string previousVulkanHint;
        if (rhi->GetApi() == PE_GRAPHICS_API_VULKAN)
        {
            const char *prev = SDL_GetHint(SDL_HINT_VIDEO_FOREIGN_WINDOW_VULKAN);
            if (prev)
            {
                hadPreviousVulkanHint = true;
                previousVulkanHint = prev;
            }
            SDL_SetHint(SDL_HINT_VIDEO_FOREIGN_WINDOW_VULKAN, "1");
            restoredVulkanHint = true;
        }

        SDL_Window *sdlWin = SDL_CreateWindowFrom(winSrc->hwnd);

        if (restoredVulkanHint)
        {
            SDL_SetHint(SDL_HINT_VIDEO_FOREIGN_WINDOW_VULKAN,
                        hadPreviousVulkanHint ? previousVulkanHint.c_str() : "0");
        }

        if (!sdlWin)
        {
            PE_WARN("[WebGPU] wgpuInstanceCreateSurface: SDL_CreateWindowFrom failed: %s", SDL_GetError());
            return nullptr;
        }

        pe::Surface *peSurf = nullptr;
        try
        {
            peSurf = pe::Surface::Create(sdlWin);
        }
        catch (const std::exception &e)
        {
            PE_WARN("[WebGPU] wgpuInstanceCreateSurface: pe::Surface::Create failed: %s", e.what());
            peSurf = nullptr;
        }
        catch (...)
        {
            PE_WARN("[WebGPU] wgpuInstanceCreateSurface: pe::Surface::Create failed with unknown exception");
            peSurf = nullptr;
        }

        if (!peSurf)
        {
            SDL_DestroyWindow(sdlWin);
            return nullptr;
        }

        auto *surf = new WGPUSurfaceImpl();
        surf->rhi = rhi;
        surf->foreignWindow = sdlWin;
        surf->surface = peSurf;
        surf->swapchain = nullptr;
        surf->ownsNativeSurface = true;
        surf->ownsSwapchain = true;
        if (descriptor->label.data)
            surf->label = pwgpu::ToString(descriptor->label);
        return surf;
    }
#endif

} // namespace

extern "C"
{

    WGPUInstance wgpuCreateInstance(WGPUInstanceDescriptor const *descriptor)
    {
        if (descriptor)
        {
            if (descriptor->nextInChain != nullptr)
                return nullptr;

            if (descriptor->requiredFeatureCount > 0)
            {
                if (!descriptor->requiredFeatures)
                    return nullptr;

                for (size_t i = 0; i < descriptor->requiredFeatureCount; ++i)
                {
                    if (wgpuHasInstanceFeature(descriptor->requiredFeatures[i]) != WGPU_TRUE)
                        return nullptr;
                }
            }

            if (descriptor->requiredLimits)
            {
                if (descriptor->requiredLimits->nextInChain != nullptr)
                    return nullptr;

                if (descriptor->requiredLimits->timedWaitAnyMaxCount > kTimedWaitAnyMaxCount)
                    return nullptr;
            }
        }

        bool bootstrapped = EnsureRhiInitialized();
        if (!bootstrapped)
            return nullptr;

        auto *inst = new WGPUInstanceImpl();
        inst->rhi = &pe::GetRHI();

        if (s_standaloneBootstrapped)
        {
            inst->ownsRhi = true;
            s_standaloneRefCount.fetch_add(1, std::memory_order_relaxed);
        }

        return inst;
    }

    void wgpuInstanceAddRef(WGPUInstance instance)
    {
        if (instance)
            instance->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuInstanceRelease(WGPUInstance instance)
    {
        if (!instance)
            return;
        if (instance->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            bool wasOwner = instance->ownsRhi;
            delete instance;

            if (wasOwner && s_standaloneRefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                ShutdownStandaloneRhi();
            }
        }
    }

    WGPUSurface wgpuInstanceCreateSurface(WGPUInstance instance, WGPUSurfaceDescriptor const *descriptor)
    {
        if (instance && !instance->rhi)
        {
            if (EnsureRhiInitialized())
                instance->rhi = &pe::GetRHI();
        }

        // Prefer the instance's own RHI so multi-instance embeddings don't latch onto the global.
        pe::RHI *rhi = instance ? instance->rhi : &pe::GetRHI();
        if (!rhi || !rhi->GetImpl())
        {
            if (!EnsureRhiInitialized())
                return nullptr;
            rhi = &pe::GetRHI();
            if (instance && !instance->rhi)
                instance->rhi = rhi;
        }

        if (!descriptor || !descriptor->nextInChain)
        {
            auto *surf = new WGPUSurfaceImpl();
            surf->rhi = rhi;
            surf->surface = rhi->GetSurface();
            surf->swapchain = rhi->GetSwapchain();
            surf->ownsNativeSurface = false;
            surf->ownsSwapchain = false;
            if (descriptor && descriptor->label.data)
                surf->label = pwgpu::ToString(descriptor->label);
            return surf;
        }

#if defined(PE_WIN32)
        return CreateWindowsHwndSurface(rhi, descriptor);
#else
        PE_WARN("[WebGPU] wgpuInstanceCreateSurface: chained surface sources are not supported on this platform");
        return nullptr;
#endif
    }

    void wgpuGetInstanceFeatures(WGPUSupportedInstanceFeatures *features)
    {
        if (!features)
            return;

        constexpr size_t count = sizeof(kSupportedInstanceFeatures) / sizeof(kSupportedInstanceFeatures[0]);
        auto *arr = new WGPUInstanceFeatureName[count];
        std::memcpy(arr, kSupportedInstanceFeatures, count * sizeof(WGPUInstanceFeatureName));
        features->featureCount = count;
        features->features = arr;
    }

    WGPUStatus wgpuGetInstanceLimits(WGPUInstanceLimits *limits)
    {
        if (!limits || limits->nextInChain != nullptr)
            return WGPUStatus_Error;

        limits->timedWaitAnyMaxCount = kTimedWaitAnyMaxCount;
        return WGPUStatus_Success;
    }

    WGPUBool wgpuHasInstanceFeature(WGPUInstanceFeatureName feature)
    {
        for (WGPUInstanceFeatureName supported : kSupportedInstanceFeatures)
        {
            if (supported == feature)
                return WGPU_TRUE;
        }
        return WGPU_FALSE;
    }

    void wgpuAdapterInfoFreeMembers(WGPUAdapterInfo adapterInfo)
    {
        delete[] adapterInfo.vendor.data;
        delete[] adapterInfo.architecture.data;
        delete[] adapterInfo.device.data;
        delete[] adapterInfo.description.data;
    }

    void wgpuSupportedFeaturesFreeMembers(WGPUSupportedFeatures supportedFeatures)
    {
        delete[] supportedFeatures.features;
    }

    void wgpuSupportedInstanceFeaturesFreeMembers(WGPUSupportedInstanceFeatures supportedInstanceFeatures)
    {
        delete[] supportedInstanceFeatures.features;
    }

    void wgpuSupportedWGSLLanguageFeaturesFreeMembers(WGPUSupportedWGSLLanguageFeatures supportedWGSLLanguageFeatures)
    {
        delete[] supportedWGSLLanguageFeatures.features;
    }

    void wgpuSurfaceCapabilitiesFreeMembers(WGPUSurfaceCapabilities surfaceCapabilities)
    {
        delete[] surfaceCapabilities.formats;
        delete[] surfaceCapabilities.presentModes;
        delete[] surfaceCapabilities.alphaModes;
    }

    WGPUBool wgpuInstanceHasWGSLLanguageFeature(WGPUInstance instance, WGPUWGSLLanguageFeatureName feature)
    {
        if (!instance)
            return WGPU_FALSE;

        for (WGPUWGSLLanguageFeatureName supported : kSupportedWGSLLanguageFeatures)
        {
            if (supported == feature)
                return WGPU_TRUE;
        }
        return WGPU_FALSE;
    }

    void wgpuInstanceGetWGSLLanguageFeatures(WGPUInstance instance, WGPUSupportedWGSLLanguageFeatures *features)
    {
        if (!features)
            return;

        if (!instance)
        {
            features->featureCount = 0;
            features->features = nullptr;
            return;
        }

        constexpr size_t count =
            sizeof(kSupportedWGSLLanguageFeatures) / sizeof(kSupportedWGSLLanguageFeatures[0]);
        auto *arr = new WGPUWGSLLanguageFeatureName[count];
        std::memcpy(arr, kSupportedWGSLLanguageFeatures, count * sizeof(WGPUWGSLLanguageFeatureName));
        features->featureCount = count;
        features->features = arr;
    }

    void wgpuInstanceProcessEvents(WGPUInstance instance)
    {
        if (!instance)
            return;
        instance->futures.ProcessEvents();
    }

    WGPUFuture wgpuInstanceRequestAdapter(WGPUInstance instance,
                                          WGPURequestAdapterOptions const *options,
                                          WGPURequestAdapterCallbackInfo callbackInfo)
    {
        // Helper: register an error callback into the instance's future registry.
        auto trackError = [&](const char *msg) -> WGPUFuture
        {
            if (!instance || !callbackInfo.callback)
                return instance ? instance->futures.NextId() : WGPUFuture{0};
            auto cb = callbackInfo.callback;
            auto u1 = callbackInfo.userdata1;
            auto u2 = callbackInfo.userdata2;
            std::string captured(msg);
            return instance->futures.TrackEvent(callbackInfo.mode,
                                                [cb, u1, u2, captured]()
                                                {
                                                    WGPUStringView sv{captured.c_str(), captured.size()};
                                                    cb(WGPURequestAdapterStatus_Unavailable, nullptr, sv, u1, u2);
                                                });
        };

        if (options)
        {
            if (options->forceFallbackAdapter)
                return trackError("PhasmaWebGPU: no fallback (software) adapter available");
        }

        pe::RHI *rhi = instance ? instance->rhi : &pe::GetRHI();
        if (!rhi)
            return trackError("PhasmaWebGPU: pe::RHI is not initialized");

        const WGPUBackendType activeBackend = PeApiToWebGPUBackend(rhi->GetApi());
        if (options && options->backendType != WGPUBackendType_Undefined &&
            options->backendType != activeBackend)
            return trackError("PhasmaWebGPU: requested backend is not the active pe::RHI backend");
        if (rhi->GetApi() == PE_GRAPHICS_API_VULKAN && !GetVulkanGpu(*rhi))
            return trackError("PhasmaWebGPU: Vulkan pe::RHI is missing a physical device");
        if (rhi->GetApi() != PE_GRAPHICS_API_VULKAN &&
            rhi->GetApi() != PE_GRAPHICS_API_DX12)
            return trackError("PhasmaWebGPU: active pe::RHI backend is not supported");

        auto *adapter = new WGPUAdapterImpl();
        adapter->rhi = rhi;
        adapter->instance = instance;
        wgpuInstanceAddRef(instance);
        adapter->adapterInfo = rhi->GetGpuAdapterInfo();
        adapter->featureSupport = rhi->GetGpuFeatureSupport();
        adapter->deviceName = rhi->GetGpuName();
        adapter->vendorName = VendorIdToString(adapter->adapterInfo.vendorId);
        adapter->architecture = "";
        adapter->driverDescription = PeApiDriverDescription(rhi->GetApi());
        adapter->adapterType = PeAdapterTypeToWebGPU(adapter->adapterInfo.type);
        adapter->backendType = activeBackend;

        if (rhi->GetApi() == PE_GRAPHICS_API_VULKAN)
        {
            adapter->gpu = GetVulkanGpu(*rhi);

            VkPhysicalDevice vkGpu = static_cast<VkPhysicalDevice>(adapter->gpu);
            vkGetPhysicalDeviceProperties(vkGpu, &adapter->vkProps);
            vkGetPhysicalDeviceFeatures(vkGpu, &adapter->vkFeatures);

            adapter->adapterInfo.vendorId = adapter->vkProps.vendorID;
            adapter->adapterInfo.deviceId = adapter->vkProps.deviceID;
            adapter->deviceName = adapter->vkProps.deviceName;
            adapter->vendorName = VendorIdToString(adapter->vkProps.vendorID);
            adapter->adapterType = PeAdapterTypeToWebGPU(adapter->adapterInfo.type);

            // Extended caps outside core VkPhysicalDeviceFeatures (shaderFloat16,
            // 16-bit storage/input-output, depthClipEnable).
            // Safe to chain unsupported extension structs — the driver leaves the bool as 0.
            VkPhysicalDeviceVulkan11Features vk11Features{};
            vk11Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
            VkPhysicalDeviceVulkan12Features vk12Features{};
            vk12Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
            VkPhysicalDeviceVulkan13Features vk13Features{};
            vk13Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
            VkPhysicalDeviceDepthClipEnableFeaturesEXT depthClipFeatures{};
            depthClipFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT;
            vk11Features.pNext = &vk12Features;
            vk12Features.pNext = &vk13Features;
            vk13Features.pNext = &depthClipFeatures;
            VkPhysicalDeviceFeatures2 features2{};
            features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            features2.pNext = &vk11Features;
            vkGetPhysicalDeviceFeatures2(vkGpu, &features2);
            adapter->chainedCaps.shaderFloat16 = vk12Features.shaderFloat16 != 0;
            adapter->chainedCaps.storageInputOutput16 = vk11Features.storageInputOutput16 != 0;
            adapter->chainedCaps.storageBuffer16 = vk11Features.storageBuffer16BitAccess != 0 &&
                                                   vk11Features.uniformAndStorageBuffer16BitAccess != 0;
            adapter->chainedCaps.depthClipEnable = depthClipFeatures.depthClipEnable != 0;
            adapter->featureSupport.textureCompressionBC =
                adapter->vkFeatures.textureCompressionBC != 0;
            adapter->featureSupport.textureCompressionETC2 =
                adapter->vkFeatures.textureCompressionETC2 != 0;
            adapter->featureSupport.textureCompressionASTC =
                adapter->vkFeatures.textureCompressionASTC_LDR != 0;
            adapter->featureSupport.drawIndirectFirstInstance =
                adapter->vkFeatures.drawIndirectFirstInstance != 0;
            adapter->featureSupport.timestampQuery =
                adapter->vkProps.limits.timestampComputeAndGraphics != 0;
            adapter->featureSupport.dualSourceBlending =
                adapter->vkFeatures.dualSrcBlend != 0;
            adapter->featureSupport.shaderClipDistance =
                adapter->vkFeatures.shaderClipDistance != 0;
            adapter->featureSupport.shaderFloat16 = adapter->chainedCaps.shaderFloat16;
            adapter->featureSupport.storageInputOutput16 =
                adapter->chainedCaps.storageInputOutput16;
            adapter->featureSupport.depthClipControl = adapter->chainedCaps.depthClipEnable;
            adapter->featureSupport.depthClamp = adapter->vkFeatures.depthClamp != 0;
            adapter->featureSupport.geometryShader = adapter->vkFeatures.geometryShader != 0;

            VkPhysicalDeviceVulkan11Properties vk11Props{};
            vk11Props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES;
            VkPhysicalDeviceVulkan13Properties vk13Props{};
            vk13Props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
            vk11Props.pNext = &vk13Props;
            VkPhysicalDeviceProperties2 props2{};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &vk11Props;
            vkGetPhysicalDeviceProperties2(vkGpu, &props2);

            constexpr VkSubgroupFeatureFlags kRequiredOps =
                VK_SUBGROUP_FEATURE_BASIC_BIT |
                VK_SUBGROUP_FEATURE_VOTE_BIT |
                VK_SUBGROUP_FEATURE_BALLOT_BIT |
                VK_SUBGROUP_FEATURE_ARITHMETIC_BIT |
                VK_SUBGROUP_FEATURE_SHUFFLE_BIT |
                VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT |
                VK_SUBGROUP_FEATURE_QUAD_BIT;
            const bool opsSupported =
                (vk11Props.subgroupSupportedOperations & kRequiredOps) == kRequiredOps;
            // WGSL allows subgroup operations in compute and fragment shaders.
            constexpr VkShaderStageFlags kRequiredStages = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
            const bool stagesSupported =
                (vk11Props.subgroupSupportedStages & kRequiredStages) == kRequiredStages;
            adapter->chainedCaps.subgroups = opsSupported && stagesSupported;

            if (adapter->chainedCaps.subgroups)
            {
                if (vk13Props.minSubgroupSize != 0 && vk13Props.maxSubgroupSize != 0)
                {
                    adapter->chainedCaps.subgroupMinSize = vk13Props.minSubgroupSize;
                    adapter->chainedCaps.subgroupMaxSize = vk13Props.maxSubgroupSize;
                }
                else if (vk11Props.subgroupSize != 0)
                {
                    adapter->chainedCaps.subgroupMinSize = vk11Props.subgroupSize;
                    adapter->chainedCaps.subgroupMaxSize = vk11Props.subgroupSize;
                }
            }

            const bool vk13Enabled = rhi->GetCaps().effectiveApiVersion >= VK_API_VERSION_1_3;
            const bool hasComputeRequiredSubgroupSize =
                (vk13Props.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0;
            const bool hasSubgroupBounds =
                adapter->chainedCaps.subgroupMinSize != 0 &&
                adapter->chainedCaps.subgroupMaxSize != 0;
            adapter->chainedCaps.maxComputeWorkgroupSubgroups =
                vk13Enabled ? vk13Props.maxComputeWorkgroupSubgroups : 0u;
            adapter->chainedCaps.subgroupSizeControl =
                adapter->chainedCaps.subgroups &&
                vk13Enabled &&
                vk13Features.subgroupSizeControl != 0 &&
                hasComputeRequiredSubgroupSize &&
                hasSubgroupBounds;
        }
#if defined(PE_WIN32)
        else if (rhi->GetApi() == PE_GRAPHICS_API_DX12)
        {
            auto *dx12 = static_cast<pe::Dx12RhiImpl *>(rhi->GetImpl());
            ID3D12Device *dxDev = dx12 ? dx12->GetDevice() : nullptr;
            if (dxDev)
            {
                auto isPowerOfTwo = [](uint32_t v)
                {
                    return v != 0 && (v & (v - 1u)) == 0;
                };

                D3D12_FEATURE_DATA_D3D12_OPTIONS1 opts1{};
                const HRESULT hr1 = dxDev->CheckFeatureSupport(
                    D3D12_FEATURE_D3D12_OPTIONS1, &opts1, sizeof(opts1));

                D3D12_FEATURE_DATA_D3D12_OPTIONS4 opts4{};
                const HRESULT hr4 = dxDev->CheckFeatureSupport(
                    D3D12_FEATURE_D3D12_OPTIONS4, &opts4, sizeof(opts4));

                D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
                const HRESULT hrSm = dxDev->CheckFeatureSupport(
                    D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm));

                const bool validWaveRange =
                    opts1.WaveLaneCountMin >= 4 &&
                    opts1.WaveLaneCountMax >= opts1.WaveLaneCountMin &&
                    isPowerOfTwo(opts1.WaveLaneCountMin) &&
                    isPowerOfTwo(opts1.WaveLaneCountMax);
                adapter->chainedCaps.subgroups =
                    SUCCEEDED(hr1) &&
                    opts1.WaveOps != FALSE &&
                    validWaveRange;

                if (adapter->chainedCaps.subgroups)
                {
                    adapter->chainedCaps.subgroupMinSize =
                        std::clamp<uint32_t>(opts1.WaveLaneCountMin, 4u, 128u);
                    adapter->chainedCaps.subgroupMaxSize =
                        std::clamp<uint32_t>(opts1.WaveLaneCountMax,
                                             adapter->chainedCaps.subgroupMinSize,
                                             128u);
                }

                adapter->chainedCaps.subgroupSizeControl =
                    adapter->chainedCaps.subgroups &&
                    SUCCEEDED(hrSm) &&
                    sm.HighestShaderModel >= D3D_SHADER_MODEL_6_6;

                if (SUCCEEDED(hr4) && opts4.Native16BitShaderOpsSupported != FALSE)
                {
                    adapter->chainedCaps.shaderFloat16 = true;
                    adapter->chainedCaps.storageBuffer16 = true;
                    adapter->featureSupport.shaderFloat16 = true;
                }

                // D3D12 rasterizer DepthClipEnable = FALSE natively provides unclipped depth.
                adapter->chainedCaps.depthClipEnable = true;
                adapter->featureSupport.depthClipControl = true;

                // D3D12 ExecuteIndirect natively supports StartInstanceLocation and
                // ExecuteDx12IndirectDraw forwards firstInstance to b0 c4.
                adapter->featureSupport.drawIndirectFirstInstance = true;
            }
        }
#endif

        pwgpu_PopulateAdapterFeatureCache(*adapter);

        // Spec §4.2.1: adapter must expose BC or (ETC2 AND ASTC).
        const bool hasBC = adapter->featureSupport.textureCompressionBC &&
                           adapter->textureCompressionBcFullySupported;
        const bool hasETC2 = adapter->featureSupport.textureCompressionETC2;
        const bool hasASTC = adapter->featureSupport.textureCompressionASTC;
        if (!hasBC && !(hasETC2 && hasASTC))
        {
            delete adapter;
            return trackError(
                "PhasmaWebGPU: GPU fails W3C §4.2.1 adapter capability guarantee "
                "(needs BC or (ETC2 + ASTC) texture compression)");
        }

        {
            WGPULimits adapterLim{};
            pwgpu::FillLimitsFromCore(adapterLim, rhi->GetGpuLimits(), rhi->GetApi());
            std::string badField;
            if (pwgpu::ValidateAdapterLimits(adapterLim, badField) != WGPUStatus_Success)
            {
                delete adapter;
                std::string errMsg = "PhasmaWebGPU: GPU fails W3C §4.2.1 default-or-better limit '" +
                                     badField + "'";
                return trackError(errMsg.c_str());
            }
        }

        if (!instance || !callbackInfo.callback)
            return instance ? instance->futures.NextId() : WGPUFuture{0};

        auto cb = callbackInfo.callback;
        auto u1 = callbackInfo.userdata1;
        auto u2 = callbackInfo.userdata2;
        return instance->futures.TrackEvent(callbackInfo.mode,
                                            [cb, u1, u2, adapter]()
                                            {
                                                cb(WGPURequestAdapterStatus_Success, adapter, {nullptr, 0}, u1, u2);
                                            });
    }

    WGPUWaitStatus wgpuInstanceWaitAny(WGPUInstance instance,
                                       size_t futureCount,
                                       WGPUFutureWaitInfo *futures,
                                       uint64_t timeoutNS)
    {
        if (!instance)
            return WGPUWaitStatus_Error;
        return instance->futures.WaitAny(futureCount, futures, timeoutNS);
    }

} // extern "C"
