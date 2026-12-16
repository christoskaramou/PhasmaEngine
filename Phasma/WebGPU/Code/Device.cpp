#include "Device.h"
#include "API/RHI.h"
#include "API/Vulkan/RHI_Vulkan.h"
#include "API/Vulkan/VulkanCommandBufferImpl.h"
#include "API/Vulkan/VulkanRHITypeUtils.h"
#include "Buffer.h"
#include "Texture.h"
#include "API/Semaphore.h"
#include "API/Queue.h"
#include "FormatMap.h"
#include "Sampler.h"
#include "BindGroup.h"
#include "ExternalTexture.h"
#include "PipelineLayout.h"
#include "PipelineCreation.h"
#include "Reflect.h"
#include "ShaderModule.h"
#include "RenderPipeline.h"
#include "ComputePipeline.h"
#include "CommandEncoder.h"
#include "ComputePass.h"
#include "RenderPass.h"
#include "DescriptorBuffer.h"
#include "Instance.h"
#include "RenderBundle.h"
#include "QuerySet.h"
#include "QueryCommands.h"
#include "WGPULimits.h"
#include "Wgsl.h"
#include "Utils.h"

namespace
{
    WGPUTextureFormat TextureFormatFromReflectionString(const std::string &format)
    {
        if (format == "r8unorm")
            return WGPUTextureFormat_R8Unorm;
        if (format == "r8snorm")
            return WGPUTextureFormat_R8Snorm;
        if (format == "r8uint")
            return WGPUTextureFormat_R8Uint;
        if (format == "r8sint")
            return WGPUTextureFormat_R8Sint;
        if (format == "r16uint")
            return WGPUTextureFormat_R16Uint;
        if (format == "r16sint")
            return WGPUTextureFormat_R16Sint;
        if (format == "r16float")
            return WGPUTextureFormat_R16Float;
        if (format == "rg8unorm")
            return WGPUTextureFormat_RG8Unorm;
        if (format == "rg8snorm")
            return WGPUTextureFormat_RG8Snorm;
        if (format == "rg8uint")
            return WGPUTextureFormat_RG8Uint;
        if (format == "rg8sint")
            return WGPUTextureFormat_RG8Sint;
        if (format == "r32uint")
            return WGPUTextureFormat_R32Uint;
        if (format == "r32sint")
            return WGPUTextureFormat_R32Sint;
        if (format == "r32float")
            return WGPUTextureFormat_R32Float;
        if (format == "rg16uint")
            return WGPUTextureFormat_RG16Uint;
        if (format == "rg16sint")
            return WGPUTextureFormat_RG16Sint;
        if (format == "rg16float")
            return WGPUTextureFormat_RG16Float;
        if (format == "rgba8unorm")
            return WGPUTextureFormat_RGBA8Unorm;
        if (format == "rgba8snorm")
            return WGPUTextureFormat_RGBA8Snorm;
        if (format == "rgba8uint")
            return WGPUTextureFormat_RGBA8Uint;
        if (format == "rgba8sint")
            return WGPUTextureFormat_RGBA8Sint;
        if (format == "bgra8unorm")
            return WGPUTextureFormat_BGRA8Unorm;
        if (format == "rgb10a2uint")
            return WGPUTextureFormat_RGB10A2Uint;
        if (format == "rgb10a2unorm")
            return WGPUTextureFormat_RGB10A2Unorm;
        if (format == "rg11b10ufloat")
            return WGPUTextureFormat_RG11B10Ufloat;
        if (format == "rg32uint")
            return WGPUTextureFormat_RG32Uint;
        if (format == "rg32sint")
            return WGPUTextureFormat_RG32Sint;
        if (format == "rg32float")
            return WGPUTextureFormat_RG32Float;
        if (format == "rgba16uint")
            return WGPUTextureFormat_RGBA16Uint;
        if (format == "rgba16sint")
            return WGPUTextureFormat_RGBA16Sint;
        if (format == "rgba16float")
            return WGPUTextureFormat_RGBA16Float;
        if (format == "rgba32uint")
            return WGPUTextureFormat_RGBA32Uint;
        if (format == "rgba32sint")
            return WGPUTextureFormat_RGBA32Sint;
        if (format == "rgba32float")
            return WGPUTextureFormat_RGBA32Float;
        if (format == "r16unorm")
            return WGPUTextureFormat_R16Unorm;
        if (format == "r16snorm")
            return WGPUTextureFormat_R16Snorm;
        if (format == "rg16unorm")
            return WGPUTextureFormat_RG16Unorm;
        if (format == "rg16snorm")
            return WGPUTextureFormat_RG16Snorm;
        if (format == "rgba16unorm")
            return WGPUTextureFormat_RGBA16Unorm;
        if (format == "rgba16snorm")
            return WGPUTextureFormat_RGBA16Snorm;
        return WGPUTextureFormat_Undefined;
    }

    bool HasCompilationError(const std::vector<WGPUCompilationMessageStorage> &messages)
    {
        for (const auto &msg : messages)
        {
            if (msg.type == WGPUCompilationMessageType_Error)
                return true;
        }
        return false;
    }

    bool PopulateStaticallyUsed(const WGPUShaderModuleImpl *module,
                                const std::string &entryPoint,
                                std::set<pwgpu::BindingKey> &usedOut,
                                std::set<std::string> *usedNamesOut = nullptr,
                                std::set<pwgpu::BindingResourceKey> *usedResourcesOut = nullptr,
                                pwgpu::BindingTextureFormatMap *storageTextureFormatsOut = nullptr,
                                std::unordered_map<uint64_t, uint64_t> *wgslMinBindingSizesOut = nullptr)
    {
        if (!module || !module->reflection.present)
            return false;
        for (const auto &ep : module->reflection.entryPoints)
        {
            if (ep.name == entryPoint)
            {
                for (const auto &b : ep.staticallyUsed)
                {
                    usedOut.insert({b.group, b.binding});
                    if (usedNamesOut && !b.name.empty())
                        usedNamesOut->insert(b.name);
                    if (usedResourcesOut && !b.kind.empty())
                        usedResourcesOut->insert({b.group, b.binding, b.kind});
                    if (storageTextureFormatsOut && b.kind == "storage-texture" &&
                        !b.format.empty())
                    {
                        WGPUTextureFormat format =
                            TextureFormatFromReflectionString(b.format);
                        if (format != WGPUTextureFormat_Undefined)
                            (*storageTextureFormatsOut)[{b.group, b.binding}] = format;
                    }
                    if (wgslMinBindingSizesOut && b.minBindingSize > 0)
                    {
                        const uint64_t key = (static_cast<uint64_t>(b.group) << 32) | b.binding;
                        uint64_t &slot = (*wgslMinBindingSizesOut)[key];
                        if (b.minBindingSize > slot)
                            slot = b.minBindingSize;
                    }
                }
                return true;
            }
        }
        return false;
    }

    // The immediate data a pipeline's stages statically use: the largest SizeOf over the stages and the union of
    // their accessible 32-bit slots. Both stay zero for SPIR-V modules, which carry no reflection.
    struct PipelineImmediates
    {
        uint32_t size = 0;
        uint64_t slots = 0;

        void Add(const WGPUShaderModuleImpl *module, const std::string &entryPoint)
        {
            if (!module)
                return;

            for (const auto &ep : module->reflection.entryPoints)
            {
                if (ep.name != entryPoint)
                    continue;

                size = std::max(size, ep.immediateSize);
                slots |= ep.immediateSlots;
            }
        }

        // The default layout's immediateSize (W3C "default pipeline layout").
        uint32_t LayoutSize() const { return (size + 3u) & ~3u; }

        // An explicit layout must cover the data ("validating GPUProgrammableStage"); a default layout is created
        // through createPipelineLayout, which holds it to maxImmediateSize. Returns the error, or empty.
        std::string Validate(const WGPUDeviceImpl *device, const WGPUPipelineLayoutImpl *explicitLayout) const
        {
            if (explicitLayout && explicitLayout->immediateSize < size)
                return "the layout's immediateSize is smaller than the shader's immediate data";

            if (!explicitLayout && LayoutSize() > device->limits.maxImmediateSize)
                return "the shader's immediate data exceeds maxImmediateSize";

            return {};
        }
    };

    void AttachReflectionToStage(pwgpu::LayoutCompatStageInput &stage,
                                 const WGPUShaderModuleImpl *module,
                                 std::set<pwgpu::BindingKey> &usedOut,
                                 std::set<std::string> &usedNamesOut,
                                 std::set<pwgpu::BindingResourceKey> &usedResourcesOut,
                                 pwgpu::BindingTextureFormatMap &storageTextureFormatsOut,
                                 std::set<pwgpu::BindingKey> &cmpOut,
                                 const std::string &entryPoint)
    {
        if (!module || !module->reflection.present)
            return;
        for (const auto &b : module->reflection.comparisonSamplers)
            cmpOut.insert({b.group, b.binding});
        stage.wgslMinBindingSizes.clear();
        stage.staticallyUsedAuthoritative =
            PopulateStaticallyUsed(module, entryPoint, usedOut, &usedNamesOut, &usedResourcesOut,
                                   &storageTextureFormatsOut, &stage.wgslMinBindingSizes);
        stage.staticallyUsed = &usedOut;
        stage.staticallyUsedNames = &usedNamesOut;
        stage.staticallyUsedResources = &usedResourcesOut;
        stage.storageTextureFormats = &storageTextureFormatsOut;
        stage.comparisonSamplers = &cmpOut;
    }

    // Same as the LayoutCompatStageInput variant but only sets
    // staticallyUsed (auto-layout doesn't need comparisonSamplers).
    void AttachReflectionToStage(pwgpu::AutoLayoutStageInput &stage,
                                 const WGPUShaderModuleImpl *module,
                                 std::set<pwgpu::BindingKey> &usedOut,
                                 std::set<std::string> &usedNamesOut,
                                 std::set<pwgpu::BindingResourceKey> &usedResourcesOut,
                                 pwgpu::BindingTextureFormatMap &storageTextureFormatsOut,
                                 const std::string &entryPoint)
    {
        if (!module || !module->reflection.present)
            return;
        stage.wgslMinBindingSizes.clear();
        stage.staticallyUsedAuthoritative =
            PopulateStaticallyUsed(module, entryPoint, usedOut, &usedNamesOut, &usedResourcesOut,
                                   &storageTextureFormatsOut, &stage.wgslMinBindingSizes);
        stage.staticallyUsed = &usedOut;
        stage.staticallyUsedNames = &usedNamesOut;
        stage.staticallyUsedResources = &usedResourcesOut;
        stage.storageTextureFormats = &storageTextureFormatsOut;
    }

    // §10.3.2.3 pipeline-overridable constants validation. entryPoint scopes
    // the "missing required override" check; legacy module-wide bool is the
    // fallback for shader modules without per-EP reflection.
    std::string ValidateStageConstants(const WGPUShaderModuleImpl *sm,
                                       const std::string &stageTag,
                                       const std::string &entryPoint,
                                       size_t constantCount,
                                       const WGPUConstantEntry *constants)
    {
        if (!sm || !sm->reflection.present)
            return {};
        if (constantCount > 0 && !constants)
            return stageTag + ".constants is null with nonzero constantCount";

        for (size_t i = 0; i < constantCount; ++i)
        {
            const WGPUConstantEntry &c = constants[i];
            std::string key = pwgpu::ToString(c.key);
            const WGPUShaderReflectionMeta::Override *found = nullptr;
            for (const auto &ov : sm->reflection.overrides)
            {
                if (ov.identifier == key)
                {
                    found = &ov;
                    break;
                }
            }
            if (!found)
                return stageTag + ".constants key \"" + key +
                       "\" does not match any pipeline-overridable constant in the shader module";

            if (!std::isfinite(c.value))
                return stageTag + ".constants[\"" + key + "\"] value must be finite";

            const std::string &t = found->type;
            if (t == "i32")
            {
                if (c.value < static_cast<double>(INT32_MIN) ||
                    c.value > static_cast<double>(INT32_MAX) ||
                    c.value != std::trunc(c.value))
                    return stageTag + ".constants[\"" + key +
                           "\"] value not convertible to i32";
            }
            else if (t == "u32")
            {
                if (c.value < 0.0 ||
                    c.value > static_cast<double>(UINT32_MAX) ||
                    c.value != std::trunc(c.value))
                    return stageTag + ".constants[\"" + key +
                           "\"] value not convertible to u32";
            }
            else if (t == "f32")
            {
                constexpr double kF32Max = 3.4028234663852886e+38;
                if (c.value < -kF32Max || c.value > kF32Max)
                    return stageTag + ".constants[\"" + key +
                           "\"] value not convertible to f32";
            }
            else if (t == "f16")
            {
                constexpr double kF16Max = 65504.0;
                if (c.value < -kF16Max || c.value > kF16Max)
                    return stageTag + ".constants[\"" + key +
                           "\"] value not convertible to f16";
            }
        }

        for (const auto &ov : sm->reflection.overrides)
        {
            if (ov.hasDefault)
                continue;
            // Non-authoritative per-EP set falls back to module-wide bool so
            // producer skew still triggers a loud "missing override" reject.
            bool used = ov.staticallyUsedByEntryPointAuthoritative
                            ? ov.staticallyUsedByEntryPoint.count(entryPoint) > 0
                            : ov.staticallyUsed;
            if (!used)
                continue;
            bool provided = false;
            for (size_t i = 0; i < constantCount; ++i)
            {
                if (pwgpu::ToString(constants[i].key) == ov.identifier)
                {
                    provided = true;
                    break;
                }
            }
            if (!provided)
                return stageTag + ".constants is missing required override \"" +
                       ov.identifier + "\"";
        }

        return {};
    }

    bool BakeStageSpirvWithConstants(WGPUDeviceImpl *device,
                                     const char *pipelineTag,
                                     const char *stageTag,
                                     const WGPUShaderModuleImpl *module,
                                     const std::string &entryPoint,
                                     size_t constantCount,
                                     const WGPUConstantEntry *constants,
                                     std::vector<uint32_t> &out,
                                     bool forceRebake = false,
                                     uint32_t *outRequiredSubgroupSize = nullptr)
    {
        if (!module || module->wgslSource.empty())
            return true;
        if (constantCount > 0 && !constants)
        {
            std::string msg = std::string(pipelineTag) + ": " +
                              stageTag + ".constants is null with nonzero constantCount";
            device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
            return false;
        }

        // Rebake only when needed: user provided constants, module-level
        // emit failed (sm->spirv empty), or an override-driven @subgroup_size
        // needs evaluation for the targeted EP per W3C §10.3.2.3.
        const bool needsRebake = forceRebake || constantCount > 0 || module->spirv.empty();
        if (!needsRebake)
            return true;

        out = pwgpu::Wgsl::BakeWithConstants(
            module->wgslSource, constantCount, constants, entryPoint, outRequiredSubgroupSize);
        if (!out.empty())
            return true;

        std::string msg = std::string(pipelineTag) +
                          ": failed to bake WGSL constants for " +
                          stageTag + " stage with entry point '" + entryPoint + "'";
        device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
        return false;
    }

    void RegisterTrackedBuffer(WGPUDeviceImpl *device, WGPUBufferImpl *buffer)
    {
        if (!device || !buffer)
            return;
        std::lock_guard<std::mutex> lock(device->trackedBuffersMutex);
        device->trackedBuffers.insert(buffer);
    }

    bool DeviceCanCreate(WGPUDeviceImpl *device, const void *descriptor,
                         const char *apiName, bool requireDescriptor)
    {
        if (!device)
            return false;
        if (device->destroyed)
        {
            std::string what = std::string("PhasmaWebGPU: ") + apiName +
                               " called on a destroyed device";
            device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(what));
            return false;
        }
        if (requireDescriptor && !descriptor)
        {
            std::string what = std::string("PhasmaWebGPU: ") + apiName +
                               " called with null descriptor";
            device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(what));
            return false;
        }
        return true;
    }
    bool DeviceHasFeature(WGPUDeviceImpl *device, WGPUFeatureName feature)
    {
        for (auto f : device->features)
        {
            if (f == feature)
                return true;
        }
        return false;
    }

    size_t MatchWgslLineBreakLen(std::string_view s, size_t i)
    {
        if (i >= s.size())
            return 0;

        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 >= 0x0Au && b0 <= 0x0Du)
            return 1;

        if (b0 == 0xC2u && i + 1 < s.size())
        {
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            if (b1 == 0x85u)
                return 2;
        }

        if (b0 == 0xE2u && i + 2 < s.size())
        {
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            if (b1 == 0x80u && (b2 == 0xA8u || b2 == 0xA9u))
                return 3;
        }

        return 0;
    }

    size_t MatchWgslBlankspaceLen(std::string_view s, size_t i)
    {
        const size_t lbLen = MatchWgslLineBreakLen(s, i);
        if (lbLen > 0)
            return lbLen;

        if (i >= s.size())
            return 0;

        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 == 0x20u || b0 == 0x09u)
            return 1;

        if (b0 == 0xE2u && i + 2 < s.size())
        {
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            if (b1 == 0x80u && (b2 == 0x8Eu || b2 == 0x8Fu))
                return 3;
        }

        return 0;
    }

    std::string MaskWgslCommentsForScan(const std::string &source)
    {
        std::string masked = source;
        size_t i = 0;

        while (i < masked.size())
        {
            if (i + 1 < masked.size() && masked[i] == '/' && masked[i + 1] == '/')
            {
                masked[i] = ' ';
                masked[i + 1] = ' ';
                i += 2;

                while (i < masked.size())
                {
                    const size_t lbLen = MatchWgslLineBreakLen(masked, i);
                    if (lbLen > 0)
                    {
                        for (size_t k = 0; k < lbLen; ++k)
                            masked[i + k] = ' ';

                        i += lbLen;
                        break;
                    }

                    masked[i] = ' ';
                    ++i;
                }

                continue;
            }

            if (i + 1 < masked.size() && masked[i] == '/' && masked[i + 1] == '*')
            {
                masked[i] = ' ';
                masked[i + 1] = ' ';
                i += 2;
                int depth = 1;

                while (i < masked.size() && depth > 0)
                {
                    if (i + 1 < masked.size() && masked[i] == '/' && masked[i + 1] == '*')
                    {
                        masked[i] = ' ';
                        masked[i + 1] = ' ';
                        ++depth;
                        i += 2;
                        continue;
                    }

                    if (i + 1 < masked.size() && masked[i] == '*' && masked[i + 1] == '/')
                    {
                        masked[i] = ' ';
                        masked[i + 1] = ' ';
                        --depth;
                        i += 2;
                        continue;
                    }

                    masked[i] = ' ';
                    ++i;
                }

                continue;
            }

            const size_t bsLen = MatchWgslBlankspaceLen(masked, i);
            if (bsLen > 0)
            {
                for (size_t k = 0; k < bsLen; ++k)
                    masked[i + k] = ' ';

                i += bsLen;
                continue;
            }

            ++i;
        }

        return masked;
    }

    // First WGSL `enable` extension whose device feature is missing, or nullptr.
    // naga accepts every extension it knows, whatever the device supports.
    const char *MissingWgslExtensionFeature(WGPUDeviceImpl *device, const std::string &source)
    {
        static constexpr std::pair<std::string_view, WGPUFeatureName> kExtensions[] = {
            {"f16", WGPUFeatureName_ShaderF16},
            {"clip_distances", WGPUFeatureName_ClipDistances},
            {"dual_source_blending", WGPUFeatureName_DualSourceBlending},
            {"subgroups", WGPUFeatureName_Subgroups},
            {"subgroup_size_control", WGPUFeatureName_SubgroupSizeControl},
            {"primitive_index", WGPUFeatureName_PrimitiveIndex},
            {"atomic_vec2u_min_max", WGPUFeatureName_AtomicVec2uMinMax},
        };

        const std::string masked = MaskWgslCommentsForScan(source);

        auto isIdentChar = [](char c)
        {
            const unsigned char uc = static_cast<unsigned char>(c);
            return std::isalnum(uc) || uc == '_' || uc >= 0x80u;
        };

        for (size_t pos = masked.find("enable"); pos != std::string::npos; pos = masked.find("enable", pos))
        {
            const size_t start = pos;
            pos += 6;

            // A directive starts the module or follows another directive's `;`.
            const size_t before = start == 0 ? std::string::npos : masked.find_last_not_of(' ', start - 1);
            const bool startsStatement = before == std::string::npos || masked[before] == ';';
            const bool wordBoundary = (start == 0 || !isIdentChar(masked[start - 1])) &&
                                      (pos >= masked.size() || !isIdentChar(masked[pos]));
            if (!startsStatement || !wordBoundary)
                continue;

            const size_t end = masked.find(';', pos);
            if (end == std::string::npos)
                break;

            std::string_view list(masked.data() + pos, end - pos);
            while (!list.empty())
            {
                const size_t comma = list.find(',');
                std::string_view name = list.substr(0, comma);
                list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);

                const size_t first = name.find_first_not_of(' ');
                if (first == std::string_view::npos)
                    continue;

                name = name.substr(first, name.find_last_not_of(' ') - first + 1);

                for (const auto &[extension, feature] : kExtensions)
                {
                    if (name == extension && !DeviceHasFeature(device, feature))
                        return extension.data();
                }
            }
        }

        return nullptr;
    }

    bool BindGroupLayoutUsableOnDevice(const WGPUBindGroupLayoutImpl *layout,
                                       const WGPUDeviceImpl *device)
    {
        return layout && !layout->invalid && layout->device == device;
    }

    bool SamplerUsableOnDevice(const WGPUSamplerImpl *sampler,
                               const WGPUDeviceImpl *device)
    {
        return sampler && !sampler->invalid && sampler->device == device;
    }

    const WGPUExternalTextureBindingEntry *
    GetExternalTextureBindingEntry(const WGPUBindGroupEntry &entry)
    {
        return pwgpu::FindChained<WGPUExternalTextureBindingEntry>(
            entry.nextInChain, WGPUSType_ExternalTextureBindingEntry);
    }

    WGPUTextureViewImpl *ResolveExternalTextureView(const WGPUBindGroupEntry &entry)
    {
        const WGPUExternalTextureBindingEntry *externalEntry =
            GetExternalTextureBindingEntry(entry);
        if (externalEntry && externalEntry->externalTexture)
            return externalEntry->externalTexture->view;

        return entry.textureView;
    }

    bool IsBindableExternalTextureFormat(WGPUTextureFormat format)
    {
        return format == WGPUTextureFormat_RGBA8Unorm ||
               format == WGPUTextureFormat_BGRA8Unorm ||
               format == WGPUTextureFormat_RGBA16Float;
    }

    const char *ValidateExternalTextureBindingResource(
        WGPUDeviceImpl *device,
        const WGPUBindGroupEntry &entry,
        WGPUTextureViewImpl *&resolvedView,
        bool &usedDestroyedResource)
    {
        resolvedView = nullptr;

        const WGPUExternalTextureBindingEntry *externalEntry =
            GetExternalTextureBindingEntry(entry);
        if (externalEntry && externalEntry->externalTexture)
        {
            if (entry.textureView != nullptr)
                return "bind group entry cannot set both textureView and externalTexture";

            WGPUExternalTextureImpl *et = externalEntry->externalTexture;
            if (et->device != device)
                return "externalTexture resource device mismatch";
            if (et->invalid)
                return "externalTexture resource is invalid";
            if (et->expired)
                return "externalTexture is expired";

            resolvedView = et->view;
            if (!resolvedView || !resolvedView->texture)
                return "externalTexture view has no backing texture";
        }
        else
        {
            resolvedView = entry.textureView;
            if (!resolvedView)
                return "layout expects externalTexture but entry has no textureView";
        }

        if (!resolvedView->texture)
            return "externalTexture view has no backing texture";
        if (resolvedView->texture->invalid)
            return "externalTexture resource is invalid";
        if (resolvedView->texture->device != device)
            return "externalTexture resource device mismatch";

        // A destroyed texture's native views are released, so only its recorded state is checked.
        const bool destroyed = resolvedView->texture->destroyed;
        if (destroyed)
            usedDestroyedResource = true;

        if (!(resolvedView->usage & WGPUTextureUsage_TextureBinding))
            return "externalTexture view missing TEXTURE_BINDING usage";
        if (!destroyed && !pwgpu::TextureBindingImageView(resolvedView))
            return "externalTexture view native TEXTURE_BINDING view is invalid";
        if (resolvedView->dimension != WGPUTextureViewDimension_2D)
            return "externalTexture view dimension must be 2d";
        if (resolvedView->mipLevelCount != 1)
            return "externalTexture view must have mipLevelCount = 1";
        if (!IsBindableExternalTextureFormat(resolvedView->format))
            return "externalTexture view format must be rgba8unorm, bgra8unorm, or rgba16float";
        if (resolvedView->texture->sampleCount != 1)
            return "externalTexture texture sampleCount must be 1";

        return nullptr;
    }

    const pe::DescriptorBindingInfo *
    DescriptorBindingInfoForBinding(const WGPUBindGroupLayoutImpl *layout, uint32_t binding)
    {
        if (!layout)
            return nullptr;
        for (const auto &info : layout->bindingInfos)
        {
            if (info.binding == binding)
                return &info;
        }
        return nullptr;
    }

    bool DescriptorBufferBindingOffset(const WGPUBindGroupLayoutImpl *layout,
                                       uint32_t binding,
                                       uint64_t &outOffset)
    {
        if (!layout)
            return false;
        for (size_t i = 0; i < layout->bindingInfos.size() &&
                           i < layout->descriptorBufferBindingOffsets.size();
             ++i)
        {
            if (layout->bindingInfos[i].binding == binding)
            {
                outOffset = layout->descriptorBufferBindingOffsets[i];
                return true;
            }
        }
        return false;
    }

    bool WriteDescriptorBufferBytes(WGPUBindGroupImpl *bg,
                                    uint32_t binding,
                                    PeBindingType type,
                                    const VkDescriptorGetInfoEXT &getInfo)
    {
        if (!bg || !bg->descriptorBufferValid || !bg->device ||
            !bg->device->descriptorBuffer.buffer ||
            !bg->device->descriptorBuffer.buffer->Data())
            return false;

        const size_t descriptorSize =
            pwgpu::DescriptorBufferDescriptorSize(bg->device, type);
        if (descriptorSize == 0)
            return false;

        uint64_t bindingOffset = 0;
        if (!DescriptorBufferBindingOffset(bg->layout, binding, bindingOffset))
            return false;
        if (bindingOffset + descriptorSize > bg->layout->descriptorBufferLayoutSize)
            return false;

        auto *base = static_cast<uint8_t *>(bg->device->descriptorBuffer.buffer->Data());
        void *dst = base + bg->descriptorBufferOffset + bindingOffset;
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDescriptorEXT(
            static_cast<VkDevice>(pe::VulkanRhi::Device()),
            &getInfo,
            descriptorSize,
            dst);
        return true;
    }

    bool WriteDescriptorBufferBinding(WGPUBindGroupImpl *bg,
                                      const WGPUBindGroupLayoutEntryResolved &le,
                                      const WGPUBindGroupEntry &entry)
    {
        const pe::DescriptorBindingInfo *bindingInfo =
            DescriptorBindingInfoForBinding(bg ? bg->layout : nullptr, le.binding);
        if (!bindingInfo)
            return false;

        VkDescriptorGetInfoEXT getInfo{};
        getInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT;
        getInfo.type = static_cast<VkDescriptorType>(pe::ToVkDescriptorType(bindingInfo->type));

        if (le.buffer.type != WGPUBufferBindingType_BindingNotUsed && entry.buffer &&
            entry.buffer->peBuffer)
        {
            uint64_t offset = entry.offset;
            uint64_t size = entry.size;
            if (offset > entry.buffer->size)
                return false;
            if (size == WGPU_WHOLE_SIZE)
            {
                size = entry.buffer->size - offset;
            }
            else if (size > entry.buffer->size - offset)
            {
                return false;
            }

            VkDescriptorAddressInfoEXT addressInfo{};
            addressInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT;
            addressInfo.address = entry.buffer->peBuffer->GetDeviceAddress() + offset;
            addressInfo.range = size;
            addressInfo.format = VK_FORMAT_UNDEFINED;

            if (bindingInfo->type == PE_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
                getInfo.data.pUniformBuffer = &addressInfo;
            else
                // Storage, structured, and byte-address buffer descriptors all use
                // VkDescriptorAddressInfoEXT bytes in VK_EXT_descriptor_buffer.
                getInfo.data.pStorageBuffer = &addressInfo;

            return WriteDescriptorBufferBytes(bg, le.binding, bindingInfo->type, getInfo);
        }

        if (le.sampler.type != WGPUSamplerBindingType_BindingNotUsed && entry.sampler &&
            entry.sampler->sampler)
        {
            VkSampler sampler = static_cast<VkSampler>(
                pe::GetVulkanSampler(entry.sampler->sampler));
            getInfo.data.pSampler = &sampler;
            return WriteDescriptorBufferBytes(bg, le.binding, bindingInfo->type, getInfo);
        }

        if (le.texture.sampleType != WGPUTextureSampleType_BindingNotUsed ||
            le.hasExternalTexture)
        {
            WGPUTextureViewImpl *tv = le.hasExternalTexture
                                          ? ResolveExternalTextureView(entry)
                                          : entry.textureView;
            if (!tv)
                return false;

            pe::ImageView *nativeView = pwgpu::TextureBindingImageView(tv);
            if (!nativeView)
                return false;
            VkDescriptorImageInfo imageInfo{};
            imageInfo.imageView = static_cast<VkImageView>(pe::GetVulkanImageView(nativeView));
            imageInfo.imageLayout = static_cast<VkImageLayout>(
                pe::ToVkImageLayout(bindingInfo->imageLayout));
            getInfo.data.pSampledImage = &imageInfo;
            return WriteDescriptorBufferBytes(bg, le.binding, bindingInfo->type, getInfo);
        }

        if (le.storageTexture.access != WGPUStorageTextureAccess_BindingNotUsed &&
            entry.textureView)
        {
            pe::ImageView *nativeView = pwgpu::StorageBindingImageView(entry.textureView);
            if (!nativeView)
                return false;
            VkDescriptorImageInfo imageInfo{};
            imageInfo.imageView = static_cast<VkImageView>(pe::GetVulkanImageView(nativeView));
            imageInfo.imageLayout = static_cast<VkImageLayout>(
                pe::ToVkImageLayout(bindingInfo->imageLayout));
            getInfo.data.pStorageImage = &imageInfo;
            return WriteDescriptorBufferBytes(bg, le.binding, bindingInfo->type, getInfo);
        }

        return false;
    }
} // namespace

void WGPUDeviceImpl::reportError(WGPUErrorType type, WGPUStringView message)
{
    // After device.destroy(), all errors are suppressed per spec.
    if (destroyed)
        return;
    if (suppressReportError)
        return;
    {
        std::lock_guard<std::mutex> lock(errorScopeMutex);
        for (int i = static_cast<int>(errorScopeStack.size()) - 1; i >= 0; --i)
        {
            pwgpu::ErrorScope &scope = errorScopeStack[static_cast<size_t>(i)];
            bool captures = false;
            switch (scope.filter)
            {
            case WGPUErrorFilter_Validation:
                captures = (type == WGPUErrorType_Validation);
                break;
            case WGPUErrorFilter_OutOfMemory:
                captures = (type == WGPUErrorType_OutOfMemory);
                break;
            case WGPUErrorFilter_Internal:
                captures = (type == WGPUErrorType_Internal);
                break;
            default:
                break;
            }
            if (captures)
            {
                if (!scope.hasCapturedError)
                {
                    scope.hasCapturedError = true;
                    scope.capturedErrorType = type;
                    scope.capturedErrorMessage = pwgpu::ToString(message);
                }
                return;
            }
        }
    }
    if (uncapturedErrorCallbackInfo.callback)
    {
        WGPUDevice selfHandle = this;
        uncapturedErrorCallbackInfo.callback(&selfHandle,
                                             type,
                                             message,
                                             uncapturedErrorCallbackInfo.userdata1,
                                             uncapturedErrorCallbackInfo.userdata2);
    }
}

namespace pwgpu
{
    bool ValidateChainedStruct(WGPUDeviceImpl *device,
                               const WGPUChainedStruct *chain,
                               std::initializer_list<WGPUSType> allowed,
                               const char *callsite,
                               const char *structName)
    {
        bool ok = true;
        for (const WGPUChainedStruct *node = chain; node; node = node->next)
        {
            bool nodeAllowed = false;
            for (WGPUSType s : allowed)
            {
                if (node->sType == s)
                {
                    nodeAllowed = true;
                    break;
                }
            }
            if (nodeAllowed)
                continue;
            if (device)
            {
                std::string msg = std::string("PhasmaWebGPU: ") +
                                  (callsite ? callsite : "<unknown>") +
                                  ": unknown or disallowed chained sType ";
                msg += std::to_string(static_cast<uint32_t>(node->sType));
                if (structName)
                {
                    msg += " on ";
                    msg += structName;
                }
                msg += " (OutStructChainError)";
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
            }
            ok = false;
        }
        return ok;
    }
} // namespace pwgpu

extern void TeardownTextureGpuResources(WGPUTextureImpl *texture);

void WGPUDeviceImpl::ReclaimCompletedDeferredResources()
{
    if (!queue)
        return;
    pe::Semaphore *sem = queue->GetSemaphore();
    const uint64_t completed = sem ? sem->GetValue() : 0;

    std::vector<WGPUTextureImpl *> releaseAfter;
    std::vector<WGPUDescriptorBufferState::FreeSlice> slicesToFree;
    std::vector<PeBackendHandle> commandPoolsToDestroy;
    std::vector<std::function<void()>> deletersToRun;
    {
        std::lock_guard<std::mutex> lock(pendingResourceDeletionsMutex);
        auto delIt = pendingDeleters.begin();
        while (delIt != pendingDeleters.end())
        {
            if (delIt->serial <= completed)
            {
                deletersToRun.push_back(std::move(delIt->fn));
                delIt = pendingDeleters.erase(delIt);
            }
            else
            {
                ++delIt;
            }
        }

        auto it = pendingTextureDeletions.begin();
        while (it != pendingTextureDeletions.end())
        {
            if (it->serial <= completed)
            {
                TeardownTextureGpuResources(it->tex);
                releaseAfter.push_back(it->tex);
                it = pendingTextureDeletions.erase(it);
            }
            else
            {
                ++it;
            }
        }

        auto sliceIt = pendingDescriptorBufferSlices.begin();
        while (sliceIt != pendingDescriptorBufferSlices.end())
        {
            if (sliceIt->serial <= completed)
            {
                slicesToFree.push_back({sliceIt->offset, sliceIt->size});
                sliceIt = pendingDescriptorBufferSlices.erase(sliceIt);
            }
            else
            {
                ++sliceIt;
            }
        }

        auto poolIt = pendingVulkanCommandPoolDeletions.begin();
        while (poolIt != pendingVulkanCommandPoolDeletions.end())
        {
            if (poolIt->serial <= completed)
            {
                commandPoolsToDestroy.push_back(poolIt->commandPool);
                poolIt = pendingVulkanCommandPoolDeletions.erase(poolIt);
            }
            else
            {
                ++poolIt;
            }
        }
    }
    for (auto &fn : deletersToRun)
        fn();
    for (const auto &slice : slicesToFree)
        pwgpu::FreeDescriptorBufferSlice(this, slice.offset, slice.size);
    if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_VULKAN)
    {
        for (PeBackendHandle commandPool : commandPoolsToDestroy)
        {
            if (commandPool == 0)
                continue;
            pe::VulkanRhi::Device().destroyCommandPool(
                vk::CommandPool{PeFromBackendHandle<VkCommandPool>(commandPool)});
        }
    }
    for (auto *tex : releaseAfter)
        wgpuTextureRelease(tex);
}

void WGPUDeviceImpl::DeferDestroy(std::function<void()> fn)
{
    if (!fn)
        return;
    const uint64_t serial = queue ? queue->lastSubmissionSerial.load() : 0;
    if (!pwgpu::IsQueueSerialPending(this, serial))
    {
        fn();
        return;
    }
    std::lock_guard<std::mutex> lock(pendingResourceDeletionsMutex);
    pendingDeleters.push_back({serial, std::move(fn)});
}

void pwgpu::ReleaseDevice(WGPUDeviceImpl *device)
{
    if (!device)
        return;
    if (device->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
    {
        if (device->queue)
        {
            if (device->queue->peQueue)
            {
                device->queue->peQueue->WaitIdle();
                device->queue->RecyclePendingSubmits();
            }
            device->ReclaimCompletedDeferredResources();
            device->queue->device = nullptr;
            wgpuQueueRelease(device->queue);
            device->queue = nullptr;
        }
        if (device->descriptorBuffer.buffer)
            pe::Buffer::Destroy(device->descriptorBuffer.buffer);

        pwgpu::DestroyIndirectDispatchValidation(device);
        pwgpu::DestroyDx12RenderPassResources(device);
        if (device->indirectDrawPool)
            pe::VulkanRhi::Device().destroyDescriptorPool(device->indirectDrawPool);
        if (device->indirectDrawScratch)
            pe::Buffer::Destroy(device->indirectDrawScratch);

        WGPUInstance inst = device->instance;
        delete device;
        if (inst)
            wgpuInstanceRelease(inst);
    }
}

extern "C"
{

    void wgpuDeviceAddRef(WGPUDevice device)
    {
        if (!device)
            return;

        device->externalRefCount.fetch_add(1, std::memory_order_relaxed);
        device->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuDeviceRelease(WGPUDevice device)
    {
        if (!device)
            return;

        // The application's last handle destroys the device even while child objects still reference it;
        // destroy drains the queue and its deferred deletions, which drop those internal references.
        if (device->externalRefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
            wgpuDeviceDestroy(device);

        pwgpu::ReleaseDevice(device);
    }

    void wgpuDeviceDestroy(WGPUDevice device)
    {
        if (!device || device->destroyed)
            return;
        device->destroyed = true;

        {
            std::lock_guard<std::mutex> lock(device->errorScopeMutex);
            device->errorScopeStack.clear();
        }

        if (device->queue && device->queue->peQueue)
        {
            device->queue->peQueue->WaitIdle();
            device->queue->RecyclePendingSubmits();
        }
        EvictIdleDx12BindGroupDescriptors(device);

        // §7.3: unmap() all GPUBuffers from this device; mark them destroyed.
        // Snapshot under the lock, then operate outside — wgpuBufferUnmap takes
        // buffer->stateMutex and release paths may reenter trackedBuffersMutex.
        std::vector<WGPUBufferImpl *> snapshot;
        {
            std::lock_guard<std::mutex> lock(device->trackedBuffersMutex);
            snapshot.assign(device->trackedBuffers.begin(), device->trackedBuffers.end());
        }
        for (auto *buf : snapshot)
        {
            if (!buf)
                continue;
            wgpuBufferUnmap(buf);
            {
                std::lock_guard<std::mutex> lock(buf->stateMutex);
                if (buf->internalState == BufferInternalState::Destroyed)
                    continue;
                buf->internalState = BufferInternalState::Destroyed;
                if (buf->peBuffer)
                {
                    if (buf->hostVisible)
                        buf->peBuffer->Unmap();
                    pe::Buffer::Destroy(buf->peBuffer);
                    buf->peBuffer = nullptr;
                }
            }
        }

        try
        {
            device->lostPromise.set_value();
        }
        catch (const std::future_error &)
        {
            // Already satisfied — ignore.
        }

        if (device->deviceLostCallbackInfo.callback)
        {
            // Lost by releasing the last application handle: the callback gets a null device.
            const bool released = device->externalRefCount.load(std::memory_order_acquire) == 0;
            WGPUDevice reported = released ? nullptr : device;
            WGPUStringView msg = pwgpu::ToStringView("Device destroyed.");
            device->deviceLostCallbackInfo.callback(&reported,
                                                    WGPUDeviceLostReason_Destroyed,
                                                    msg,
                                                    device->deviceLostCallbackInfo.userdata1,
                                                    device->deviceLostCallbackInfo.userdata2);
        }
    }

    WGPUQueue wgpuDeviceGetQueue(WGPUDevice device)
    {
        if (!device)
            return nullptr;
        wgpuQueueAddRef(device->queue);
        return device->queue;
    }

    void wgpuDeviceGetFeatures(WGPUDevice device, WGPUSupportedFeatures *features)
    {
        if (!features)
            return;

        features->featureCount = 0;
        features->features = nullptr;
        if (!device)
            return;

        pwgpu::FillOwnedFeatures(device->features, features);
    }

    WGPUStatus wgpuDeviceGetLimits(WGPUDevice device, WGPULimits *limits)
    {
        if (!device || !limits || limits->nextInChain != nullptr)
            return WGPUStatus_Error;

        *limits = device->limits;
        return WGPUStatus_Success;
    }

    WGPUStatus wgpuDeviceGetAdapterInfo(WGPUDevice device, WGPUAdapterInfo *info)
    {
        if (!device || !info || info->nextInChain != nullptr)
            return WGPUStatus_Error;

        info->nextInChain = nullptr;
        info->vendor = pwgpu::AllocOwnedStringView(device->adapterVendor);
        info->architecture = pwgpu::AllocOwnedStringView(device->adapterArchitecture);
        info->device = pwgpu::AllocOwnedStringView(device->adapterDeviceName);
        info->description = pwgpu::AllocOwnedStringView(device->adapterDescription);
        info->adapterType = device->adapterType;
        info->backendType = device->adapterBackend;
        info->vendorID = device->adapterVendorID;
        info->deviceID = device->adapterDeviceID;
        info->subgroupMinSize = device->adapterSubgroupMinSize;
        info->subgroupMaxSize = device->adapterSubgroupMaxSize;
        return WGPUStatus_Success;
    }

    WGPUBool wgpuDeviceHasFeature(WGPUDevice device, WGPUFeatureName feature)
    {
        if (!device)
            return WGPU_FALSE;
        for (WGPUFeatureName f : device->features)
        {
            if (f == feature)
                return WGPU_TRUE;
        }
        return WGPU_FALSE;
    }

    void wgpuDeviceSetLabel(WGPUDevice device, WGPUStringView label)
    {
        if (device)
            device->label = pwgpu::ToString(label);
    }

#if defined(_WIN32)
#define PWGPU_EXT_EXPORT __declspec(dllexport)
#else
#define PWGPU_EXT_EXPORT __attribute__((visibility("default")))
#endif

    PWGPU_EXT_EXPORT void pwgpuDeviceSetUncapturedErrorCallback(
        WGPUDevice device,
        WGPUUncapturedErrorCallback callback,
        void *userdata1,
        void *userdata2)
    {
        if (!device)
            return;
        device->uncapturedErrorCallbackInfo.callback = callback;
        device->uncapturedErrorCallbackInfo.userdata1 = userdata1;
        device->uncapturedErrorCallbackInfo.userdata2 = userdata2;
    }

    void wgpuDevicePushErrorScope(WGPUDevice device, WGPUErrorFilter filter)
    {
        if (!device)
            return;

        pwgpu::ErrorScope scope;
        scope.filter = filter;

        std::lock_guard<std::mutex> lock(device->errorScopeMutex);
        if (device->destroyed)
            return;

        device->errorScopeStack.push_back(scope);
    }

    WGPUFuture wgpuDevicePopErrorScope(WGPUDevice device, WGPUPopErrorScopeCallbackInfo callbackInfo)
    {
        WGPUInstanceImpl *inst = device ? device->instance : nullptr;

        pwgpu::ErrorScope scope;
        bool deviceLost = false;
        bool haveScope = false;
        if (device)
        {
            std::lock_guard<std::mutex> lock(device->errorScopeMutex);
            if (device->destroyed)
            {
                deviceLost = true;
            }
            else if (!device->errorScopeStack.empty())
            {
                scope = device->errorScopeStack.back();
                device->errorScopeStack.pop_back();
                haveScope = true;
            }
        }

        // Per W3C WebGPU §15.2 (GPUDevice.popErrorScope step 1): once a device
        // is lost/destroyed, popErrorScope() resolves with null (NoError),
        // suppressing any pre-destroy captured errors and empty-stack rejections.
        if (deviceLost)
        {
            if (!inst || !callbackInfo.callback)
                return inst ? inst->futures.NextId() : WGPUFuture{0};

            auto cb = callbackInfo.callback;
            auto u1 = callbackInfo.userdata1;
            auto u2 = callbackInfo.userdata2;
            return inst->futures.TrackEvent(
                callbackInfo.mode,
                [cb, u1, u2]()
                {
                    cb(WGPUPopErrorScopeStatus_Success,
                       WGPUErrorType_NoError,
                       pwgpu::ToStringView(""),
                       u1,
                       u2);
                });
        }

        if (!haveScope)
        {
            if (!inst || !callbackInfo.callback)
                return inst ? inst->futures.NextId() : WGPUFuture{0};
            auto cb = callbackInfo.callback;
            auto u1 = callbackInfo.userdata1;
            auto u2 = callbackInfo.userdata2;
            return inst->futures.TrackEvent(
                callbackInfo.mode,
                [cb, u1, u2]()
                {
                    cb(WGPUPopErrorScopeStatus_Error,
                       WGPUErrorType_NoError,
                       pwgpu::ToStringView("popErrorScope: error scope stack is empty"),
                       u1,
                       u2);
                });
        }

        if (!inst || !callbackInfo.callback)
            return inst ? inst->futures.NextId() : WGPUFuture{0};
        auto cb = callbackInfo.callback;
        auto u1 = callbackInfo.userdata1;
        auto u2 = callbackInfo.userdata2;
        WGPUErrorType errType = scope.hasCapturedError ? scope.capturedErrorType : WGPUErrorType_NoError;
        std::string errMsg = scope.capturedErrorMessage;
        return inst->futures.TrackEvent(callbackInfo.mode,
                                        [cb, u1, u2, errType, errMsg]()
                                        {
                                            WGPUStringView sv{errMsg.c_str(), errMsg.size()};
                                            cb(WGPUPopErrorScopeStatus_Success, errType, sv, u1, u2);
                                        });
    }

    WGPUFuture wgpuDeviceGetLostFuture(WGPUDevice device)
    {
        if (!device || !device->instance)
            return WGPUFuture{0};

        const bool alreadyLost = device->destroyed;
        WGPUDevice devHandle = device;
        auto cb = device->deviceLostCallbackInfo.callback;
        auto u1 = device->deviceLostCallbackInfo.userdata1;
        auto u2 = device->deviceLostCallbackInfo.userdata2;

        auto fire = [devHandle, cb, u1, u2]()
        {
            if (!cb)
                return;
            WGPUDevice h = devHandle;
            cb(&h, WGPUDeviceLostReason_Destroyed,
               pwgpu::ToStringView("Device destroyed."), u1, u2);
        };

        if (alreadyLost)
            return device->instance->futures.TrackEvent(WGPUCallbackMode_AllowSpontaneous, fire);

        return device->instance->futures.TrackEvent(WGPUCallbackMode_AllowSpontaneous, fire,
                                                    device->lostFuture);
    }

    WGPUBuffer wgpuDeviceCreateBuffer(WGPUDevice device, WGPUBufferDescriptor const *descriptor)
    {
        if (!DeviceCanCreate(device, descriptor, "wgpuDeviceCreateBuffer", true))
            return nullptr;

        const WGPUBufferUsage usage = descriptor->usage;
        const uint64_t size = descriptor->size;
        const bool mappedAtCreation = descriptor->mappedAtCreation != WGPU_FALSE;

        auto reportValidation = [&](const char *what) -> WGPUBuffer
        {
            if (what)
            {
                std::string msg = std::string("wgpuDeviceCreateBuffer: ") + what;
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
            }
            auto *bad = new WGPUBufferImpl();
            bad->device = device;
            pwgpu::RetainDevice(device);
            bad->usage = usage;
            bad->size = size;
            bad->invalid = true;
            bad->internalState = BufferInternalState::Unavailable;
            bad->mapState = mappedAtCreation ? WGPUBufferMapState_Mapped : WGPUBufferMapState_Unmapped;
            if (mappedAtCreation && size > 0)
            {
                bad->shadowData.assign(static_cast<size_t>(size), 0);
                bad->mappedOffset = 0;
                bad->mappedSize = size;
                bad->mappedMode = WGPUMapMode_Write;
            }
            if (descriptor->label.data)
                bad->label = pwgpu::ToString(descriptor->label);
            RegisterTrackedBuffer(device, bad);
            return bad;
        };

        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->nextInChain, {},
                "wgpuDeviceCreateBuffer", "WGPUBufferDescriptor"))
            return reportValidation(nullptr);

        if (usage == WGPUBufferUsage_None)
            return reportValidation("descriptor.usage must not be 0");

        constexpr uint64_t kValidBufferUsageMask = 0x03FF;
        if (usage & ~kValidBufferUsageMask)
            return reportValidation("descriptor.usage contains invalid/reserved flags");

        const WGPUBufferUsage kMapReadAllowed = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
        const WGPUBufferUsage kMapWriteAllowed = WGPUBufferUsage_MapWrite | WGPUBufferUsage_CopySrc;
        if ((usage & WGPUBufferUsage_MapRead) && ((usage & ~kMapReadAllowed) != 0))
            return reportValidation("MAP_READ may only combine with COPY_DST");
        if ((usage & WGPUBufferUsage_MapWrite) && ((usage & ~kMapWriteAllowed) != 0))
            return reportValidation("MAP_WRITE may only combine with COPY_SRC");

        if (size > device->limits.maxBufferSize)
            return reportValidation("descriptor.size exceeds device.limits.maxBufferSize");

        // pe::Buffer::Create asserts on per-usage VK range limits — pre-reject as OOM.
        if ((usage & WGPUBufferUsage_Uniform) &&
            size > pe::GetRHI().GetMaxUniformBufferSize())
        {
            std::string msg = "descriptor.size exceeds Vulkan maxUniformBufferRange";
            std::string full = std::string("wgpuDeviceCreateBuffer: ") + msg;
            device->reportError(WGPUErrorType_OutOfMemory, pwgpu::ToStringView(full));
            auto *bad = new WGPUBufferImpl();
            bad->device = device;
            pwgpu::RetainDevice(device);
            bad->usage = usage;
            bad->size = size;
            bad->invalid = true;
            bad->internalState = BufferInternalState::Unavailable;
            RegisterTrackedBuffer(device, bad);
            return bad;
        }
        if ((usage & WGPUBufferUsage_Storage) &&
            size > pe::GetRHI().GetMaxStorageBufferSize())
        {
            std::string msg = "descriptor.size exceeds Vulkan maxStorageBufferRange";
            std::string full = std::string("wgpuDeviceCreateBuffer: ") + msg;
            device->reportError(WGPUErrorType_OutOfMemory, pwgpu::ToStringView(full));
            auto *bad = new WGPUBufferImpl();
            bad->device = device;
            pwgpu::RetainDevice(device);
            bad->usage = usage;
            bad->size = size;
            bad->invalid = true;
            bad->internalState = BufferInternalState::Unavailable;
            RegisterTrackedBuffer(device, bad);
            return bad;
        }

        if (mappedAtCreation && (size % 4 != 0))
            return reportValidation("mappedAtCreation requires size to be a multiple of 4");

        PeBufferUsageFlags peUsage = 0;
        if (usage & WGPUBufferUsage_CopySrc)
            peUsage |= PE_BUFFER_USAGE_TRANSFER_SRC;
        if (usage & WGPUBufferUsage_CopyDst)
            peUsage |= PE_BUFFER_USAGE_TRANSFER_DST;
        if (usage & WGPUBufferUsage_Index)
            peUsage |= PE_BUFFER_USAGE_INDEX_BUFFER;
        if (usage & WGPUBufferUsage_Vertex)
            peUsage |= PE_BUFFER_USAGE_VERTEX_BUFFER;
        if (usage & WGPUBufferUsage_Uniform)
            peUsage |= PE_BUFFER_USAGE_UNIFORM_BUFFER;
        if (usage & WGPUBufferUsage_Storage)
            peUsage |= PE_BUFFER_USAGE_STORAGE_BUFFER;
        if (device->descriptorBuffer.enabled &&
            (usage & (WGPUBufferUsage_Uniform | WGPUBufferUsage_Storage)))
            peUsage |= PE_BUFFER_USAGE_SHADER_DEVICE_ADDRESS;
        if (usage & WGPUBufferUsage_Indirect)
            peUsage |= PE_BUFFER_USAGE_INDIRECT_BUFFER;

        if ((usage & WGPUBufferUsage_Indirect) && device->rhi && device->rhi->GetApi() == PE_GRAPHICS_API_VULKAN)
        {
            // Without device addresses, copy just the draw record into a storage descriptor.
            peUsage |= device->rhi->GetCaps().bufferDeviceAddress
                           ? PE_BUFFER_USAGE_SHADER_DEVICE_ADDRESS
                           : PE_BUFFER_USAGE_TRANSFER_SRC;
        }

        if (usage & WGPUBufferUsage_QueryResolve)
            peUsage |= PE_BUFFER_USAGE_TRANSFER_DST;
        if (usage & WGPUBufferUsage_MapRead)
            peUsage |= PE_BUFFER_USAGE_TRANSFER_DST;
        if (usage & WGPUBufferUsage_MapWrite)
            peUsage |= PE_BUFFER_USAGE_TRANSFER_SRC;

        if (!peUsage)
            peUsage = PE_BUFFER_USAGE_TRANSFER_SRC;

        // mappedAtCreation without MAP_* usage stays device-local: the initial
        // contents go through shadowData and a staged upload at unmap().
        const bool needsHostAccess =
            (usage & (WGPUBufferUsage_MapRead | WGPUBufferUsage_MapWrite)) != 0;

        if (!needsHostAccess)
            peUsage |= PE_BUFFER_USAGE_TRANSFER_DST;

        PeMemoryUsage memoryUsage = PE_MEMORY_USAGE_GPU_ONLY;
        if (needsHostAccess)
        {
            if (usage & WGPUBufferUsage_MapRead)
                memoryUsage = PE_MEMORY_USAGE_GPU_TO_CPU_PERSISTENT;
            else
                memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT;
        }

        auto *buf = new WGPUBufferImpl();
        buf->device = device;
        pwgpu::RetainDevice(device);
        buf->usage = usage;
        buf->size = size;
        buf->hostVisible = needsHostAccess;
        if (descriptor->label.data)
            buf->label = pwgpu::ToString(descriptor->label);
        RegisterTrackedBuffer(device, buf);

        const std::string peName = buf->label.empty() ? std::string("wgpu_buffer") : buf->label;
        try
        {
            buf->peBuffer = pe::Buffer::Create({
                .size = size ? size : 1,
                .usage = peUsage,
                .memoryUsage = memoryUsage,
                .name = peName,
            });
        }
        catch (...)
        {
            buf->peBuffer = nullptr;
        }

        if (!buf->peBuffer)
        {
            std::string msg = "wgpuDeviceCreateBuffer: backing allocation failed";
            device->reportError(WGPUErrorType_OutOfMemory, pwgpu::ToStringView(msg));
            buf->invalid = true;
            buf->internalState = BufferInternalState::Unavailable;
            buf->mapState = mappedAtCreation ? WGPUBufferMapState_Mapped : WGPUBufferMapState_Unmapped;
            return buf;
        }

        if (needsHostAccess)
            buf->peBuffer->Map();

        if (buf->peBuffer->Data() && needsHostAccess)
        {
            std::memset(buf->peBuffer->Data(), 0, static_cast<size_t>(size));
            buf->peBuffer->Flush();
        }
        else if (mappedAtCreation && !needsHostAccess && size > 0)
        {
            buf->shadowData.assign(static_cast<size_t>(size), 0);
        }
        else if (!needsHostAccess && size > 0 && device->queue && device->queue->peQueue)
        {
            const uint64_t fillSize = size & ~uint64_t(3);
            if (fillSize > 0)
            {
                // Device-side submits must retire finished work too: a workload that only creates and destroys
                // resources never calls queue.submit, and its command buffers and deferred deletions pile up.
                device->queue->RecyclePendingSubmits();
                pe::CommandBuffer *cmd = device->queue->peQueue->AcquireCommandBuffer();
                cmd->Begin();
                cmd->FillBuffer(buf->peBuffer, 0, static_cast<size_t>(fillSize), 0);

                pe::MemoryBarrierInfo fillBarrier{};
                fillBarrier.srcStageMask = PE_STAGE_CLEAR;
                fillBarrier.srcAccessMask = PE_ACCESS_TRANSFER_WRITE;
                fillBarrier.dstStageMask = PE_STAGE_ALL_COMMANDS;
                fillBarrier.dstAccessMask = PE_ACCESS_MEMORY_READ | PE_ACCESS_MEMORY_WRITE;
                cmd->MemoryBarrier(fillBarrier);

                cmd->End();
                device->queue->peQueue->Submit(1, &cmd, nullptr, nullptr);
                const uint64_t serial = device->queue->peQueue->GetSubmissionCount();
                {
                    std::lock_guard<std::mutex> lock(device->queue->pendingMutex);
                    device->queue->pendingSubmits.push_back({cmd, serial});
                }
                device->queue->lastSubmissionSerial.store(serial, std::memory_order_release);
                buf->lastUsageSerial.store(serial, std::memory_order_release);
            }
        }

        if (mappedAtCreation)
        {
            buf->internalState = BufferInternalState::Unavailable;
            buf->mapState = WGPUBufferMapState_Mapped;
            buf->mappedOffset = 0;
            buf->mappedSize = size;
            buf->mappedMode = WGPUMapMode_Write;
        }
        else
        {
            buf->internalState = BufferInternalState::Available;
        }

        return buf;
    }

    WGPUTexture wgpuDeviceCreateTexture(WGPUDevice device, WGPUTextureDescriptor const *descriptor)
    {
        if (!DeviceCanCreate(device, descriptor, "wgpuDeviceCreateTexture", true))
            return nullptr;

        const WGPUTextureUsage usage = static_cast<WGPUTextureUsage>(descriptor->usage);
        const WGPUTextureDimension dim = descriptor->dimension;
        const WGPUTextureFormat fmt = descriptor->format;
        const uint32_t w = descriptor->size.width;
        const uint32_t h = descriptor->size.height;
        const uint32_t d = descriptor->size.depthOrArrayLayers;
        const uint32_t mips = descriptor->mipLevelCount;
        const uint32_t samples = descriptor->sampleCount;

        auto makeInvalid = [&](const char *what) -> WGPUTexture
        {
            if (what)
            {
                std::string msg = std::string("wgpuDeviceCreateTexture: ") + what;
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
            }
            auto *bad = new WGPUTextureImpl();
            bad->device = device;
            pwgpu::RetainDevice(device);
            bad->format = fmt;
            bad->usage = usage;
            bad->dimension = dim;
            bad->size = descriptor->size;
            bad->mipLevelCount = mips;
            bad->sampleCount = samples;
            bad->invalid = true;
            if (descriptor->label.data)
                bad->label = pwgpu::ToString(descriptor->label);
            return bad;
        };

        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->nextInChain,
                {WGPUSType_TextureBindingViewDimension},
                "wgpuDeviceCreateTexture", "WGPUTextureDescriptor"))
            return makeInvalid(nullptr);

        if (usage == WGPUTextureUsage_None)
            return makeInvalid("usage must not be 0");

        // Spec "allowed texture usages": the always-allowed bits; no feature adds more yet.
        constexpr WGPUTextureUsage kAllowedUsages = WGPUTextureUsage_CopySrc |
                                                    WGPUTextureUsage_CopyDst |
                                                    WGPUTextureUsage_TextureBinding |
                                                    WGPUTextureUsage_StorageBinding |
                                                    WGPUTextureUsage_RenderAttachment |
                                                    WGPUTextureUsage_TransientAttachment;
        if ((usage & ~kAllowedUsages) != 0)
            return makeInvalid("usage contains bits that are not allowed texture usages");

        if (w == 0 || h == 0 || d == 0)
            return makeInvalid("size width/height/depthOrArrayLayers must be > 0");
        if (mips == 0)
            return makeInvalid("mipLevelCount must be > 0");
        if (samples != 1 && samples != 4)
            return makeInvalid("sampleCount must be 1 or 4");

        const WGPULimits &lim = device->limits;

        if (dim == WGPUTextureDimension_1D)
        {
            if (w > lim.maxTextureDimension1D)
                return makeInvalid("1D texture width exceeds maxTextureDimension1D");
            if (h != 1)
                return makeInvalid("1D texture height must be 1");
            if (d != 1)
                return makeInvalid("1D texture depthOrArrayLayers must be 1");
            if (samples != 1)
                return makeInvalid("1D texture sampleCount must be 1");
            if (pwgpu::IsCompressedFormat(fmt) || pwgpu::IsDepthStencilFormat(fmt))
                return makeInvalid("1D texture cannot use compressed or depth/stencil format");
        }
        else if (dim == WGPUTextureDimension_2D)
        {
            if (w > lim.maxTextureDimension2D)
                return makeInvalid("2D texture width exceeds maxTextureDimension2D");
            if (h > lim.maxTextureDimension2D)
                return makeInvalid("2D texture height exceeds maxTextureDimension2D");
            if (d > lim.maxTextureArrayLayers)
                return makeInvalid("2D texture depthOrArrayLayers exceeds maxTextureArrayLayers");
        }
        else if (dim == WGPUTextureDimension_3D)
        {
            if (w > lim.maxTextureDimension3D)
                return makeInvalid("3D texture width exceeds maxTextureDimension3D");
            if (h > lim.maxTextureDimension3D)
                return makeInvalid("3D texture height exceeds maxTextureDimension3D");
            if (d > lim.maxTextureDimension3D)
                return makeInvalid("3D texture depthOrArrayLayers exceeds maxTextureDimension3D");
            if (samples != 1)
                return makeInvalid("3D texture sampleCount must be 1");
            if (pwgpu::IsBCFormat(fmt) &&
                !DeviceHasFeature(device, WGPUFeatureName_TextureCompressionBCSliced3D))
                return makeInvalid("BC format with dimension 3d requires TextureCompressionBCSliced3D feature");
            if (pwgpu::IsASTCFormat(fmt) &&
                !DeviceHasFeature(device, WGPUFeatureName_TextureCompressionASTCSliced3D))
                return makeInvalid("ASTC format with dimension 3d requires TextureCompressionASTCSliced3D feature");
            if (!pwgpu::Supports3DTexture(fmt))
                return makeInvalid("format does not support 3D textures");
        }

        if (!DeviceHasFeature(device, WGPUFeatureName_TextureCompressionUnaligned))
        {
            uint32_t blockW, blockH;
            pwgpu::GetTexelBlockSize(fmt, blockW, blockH);
            if (w % blockW != 0)
                return makeInvalid("width must be a multiple of texel block width");
            if (h % blockH != 0)
                return makeInvalid("height must be a multiple of texel block height");
        }

        const bool tier1 = DeviceHasFeature(device, WGPUFeatureName_TextureFormatsTier1);

        if (samples > 1)
        {
            if (mips != 1)
                return makeInvalid("multisampled texture mipLevelCount must be 1");
            if (d != 1)
                return makeInvalid("multisampled texture depthOrArrayLayers must be 1");
            if (usage & WGPUTextureUsage_StorageBinding)
                return makeInvalid("multisampled texture cannot include STORAGE_BINDING");
            if (!(usage & WGPUTextureUsage_RenderAttachment))
                return makeInvalid("multisampled texture must include RENDER_ATTACHMENT");
            if (!pwgpu::SupportsMultisampling(fmt) &&
                !(tier1 && pwgpu::SupportsMultisamplingTier1(fmt)))
                return makeInvalid("format does not support multisampling");
            if (fmt == WGPUTextureFormat_RG11B10Ufloat &&
                !DeviceHasFeature(device, WGPUFeatureName_RG11B10UfloatRenderable))
                return makeInvalid(
                    "multisampled RG11B10Ufloat requires RG11B10UfloatRenderable feature");
        }

        uint32_t maxMips = pwgpu::MaxMipLevelCount(dim, w, h, d);
        if (mips > maxMips)
            return makeInvalid("mipLevelCount exceeds maximum for this size/dimension");

        if (usage & WGPUTextureUsage_RenderAttachment)
        {
            if (!pwgpu::IsRenderableFormat(fmt) &&
                !(tier1 && pwgpu::IsRenderableFormatTier1(fmt)))
                return makeInvalid("RENDER_ATTACHMENT requires a renderable format");
            if (fmt == WGPUTextureFormat_RG11B10Ufloat &&
                !DeviceHasFeature(device, WGPUFeatureName_RG11B10UfloatRenderable))
                return makeInvalid(
                    "RG11B10Ufloat + RENDER_ATTACHMENT requires RG11B10UfloatRenderable feature");
            if (dim != WGPUTextureDimension_2D && dim != WGPUTextureDimension_3D)
                return makeInvalid("RENDER_ATTACHMENT requires dimension 2d or 3d");
        }

        if (usage & WGPUTextureUsage_StorageBinding)
        {
            if (!pwgpu::SupportsStorageBinding(fmt) &&
                !(tier1 && pwgpu::SupportsStorageBindingTier1(fmt)))
                return makeInvalid("STORAGE_BINDING requires a storage-capable format");
        }

        if (usage & WGPUTextureUsage_TransientAttachment)
        {
            if (usage != (WGPUTextureUsage_TransientAttachment | WGPUTextureUsage_RenderAttachment))
                return makeInvalid("TRANSIENT_ATTACHMENT must combine only with RENDER_ATTACHMENT");
            if (descriptor->viewFormatCount != 0)
                return makeInvalid("TRANSIENT_ATTACHMENT requires viewFormats to be empty");
            if (dim != WGPUTextureDimension_2D)
                return makeInvalid("TRANSIENT_ATTACHMENT requires dimension 2d");
            if (mips != 1)
                return makeInvalid("TRANSIENT_ATTACHMENT requires mipLevelCount 1");
            if (d != 1)
                return makeInvalid("TRANSIENT_ATTACHMENT requires depthOrArrayLayers 1");
        }

        if (pwgpu::IsBCFormat(fmt) && !DeviceHasFeature(device, WGPUFeatureName_TextureCompressionBC))
            return makeInvalid("BC format requires TextureCompressionBC feature");
        if (pwgpu::IsETC2Format(fmt) && !DeviceHasFeature(device, WGPUFeatureName_TextureCompressionETC2))
            return makeInvalid("ETC2/EAC format requires TextureCompressionETC2 feature");
        if (pwgpu::IsASTCFormat(fmt) && !DeviceHasFeature(device, WGPUFeatureName_TextureCompressionASTC))
            return makeInvalid("ASTC format requires TextureCompressionASTC feature");
        if (fmt == WGPUTextureFormat_Depth32FloatStencil8 &&
            !DeviceHasFeature(device, WGPUFeatureName_Depth32FloatStencil8))
            return makeInvalid("Depth32FloatStencil8 format requires Depth32FloatStencil8 feature");

        if ((usage & WGPUTextureUsage_StorageBinding) && fmt == WGPUTextureFormat_BGRA8Unorm &&
            !DeviceHasFeature(device, WGPUFeatureName_BGRA8UnormStorage))
            return makeInvalid("BGRA8Unorm + STORAGE_BINDING requires BGRA8UnormStorage feature");

        if (descriptor->viewFormatCount > 0 && !descriptor->viewFormats)
            return makeInvalid("viewFormatCount > 0 but viewFormats is null");

        for (size_t i = 0; i < descriptor->viewFormatCount; ++i)
        {
            WGPUTextureFormat vf = descriptor->viewFormats[i];
            if (pwgpu::IsBCFormat(vf) && !DeviceHasFeature(device, WGPUFeatureName_TextureCompressionBC))
                return makeInvalid("viewFormats BC format requires TextureCompressionBC feature");
            if (pwgpu::IsETC2Format(vf) && !DeviceHasFeature(device, WGPUFeatureName_TextureCompressionETC2))
                return makeInvalid("viewFormats ETC2/EAC format requires TextureCompressionETC2 feature");
            if (pwgpu::IsASTCFormat(vf) && !DeviceHasFeature(device, WGPUFeatureName_TextureCompressionASTC))
                return makeInvalid("viewFormats ASTC format requires TextureCompressionASTC feature");
            if (vf == WGPUTextureFormat_Depth32FloatStencil8 &&
                !DeviceHasFeature(device, WGPUFeatureName_Depth32FloatStencil8))
                return makeInvalid("viewFormats Depth32FloatStencil8 requires Depth32FloatStencil8 feature");
            if (!pwgpu::AreViewFormatCompatible(fmt, vf))
                return makeInvalid("viewFormats entry is not compatible with texture format");
        }

        auto *tex = new WGPUTextureImpl();
        tex->device = device;
        pwgpu::RetainDevice(device);
        tex->format = fmt;
        tex->usage = usage;
        tex->dimension = dim;
        tex->size = descriptor->size;
        tex->mipLevelCount = mips;
        tex->sampleCount = samples;
        if (descriptor->label.data)
            tex->label = pwgpu::ToString(descriptor->label);

        for (size_t i = 0; i < descriptor->viewFormatCount; ++i)
            tex->viewFormats.push_back(descriptor->viewFormats[i]);

        WGPUTextureViewDimension tbvd = WGPUTextureViewDimension_Undefined;
        if (auto *ext = pwgpu::FindChained<WGPUTextureBindingViewDimension>(
                descriptor->nextInChain, WGPUSType_TextureBindingViewDimension))
        {
            tbvd = ext->textureBindingViewDimension;
        }
        if (tbvd == WGPUTextureViewDimension_Undefined)
        {
            switch (dim)
            {
            case WGPUTextureDimension_1D:
                tbvd = WGPUTextureViewDimension_1D;
                break;
            case WGPUTextureDimension_3D:
                tbvd = WGPUTextureViewDimension_3D;
                break;
            case WGPUTextureDimension_2D:
            default:
                tbvd = (d > 1) ? WGPUTextureViewDimension_2DArray
                               : WGPUTextureViewDimension_2D;
                break;
            }
        }
        tex->textureBindingViewDimension = tbvd;

        VkFormat vkFmt = pwgpu::ResolveVkTextureFormat(fmt,
                                                       device->resolvedDepth24Plus,
                                                       device->resolvedDepth24PlusStencil8,
                                                       device->resolvedStencil8);

        pe::ImageDesc imageDesc{};
        imageDesc.format = pe::FromVkFormat(static_cast<vk::Format>(vkFmt));
        imageDesc.width = w;
        imageDesc.height = h;
        imageDesc.depth = (dim == WGPUTextureDimension_3D) ? d : 1u;
        imageDesc.mipLevels = mips;
        imageDesc.arrayLayers = (dim == WGPUTextureDimension_2D) ? d : 1u;
        imageDesc.samples = pe::FromVkSampleCount(static_cast<vk::SampleCountFlagBits>(samples));
        if (usage & WGPUTextureUsage_RenderAttachment)
        {
            if (pwgpu::IsDepthStencilFormat(fmt))
                imageDesc.clearColor = vec4(pwgpu::HasDepthAspect(fmt) ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f);
        }

        switch (dim)
        {
        case WGPUTextureDimension_1D:
            imageDesc.imageType = PE_IMAGE_TYPE_1D;
            break;
        case WGPUTextureDimension_3D:
            imageDesc.imageType = PE_IMAGE_TYPE_3D;
            break;
        default:
            imageDesc.imageType = PE_IMAGE_TYPE_2D;
            break;
        }

        PeImageUsageFlags peUsage = PE_IMAGE_USAGE_NONE;
        if (usage & WGPUTextureUsage_CopySrc)
            peUsage |= PE_IMAGE_USAGE_TRANSFER_SRC;
        if (usage & WGPUTextureUsage_CopyDst)
            peUsage |= PE_IMAGE_USAGE_TRANSFER_DST;
        if (usage & WGPUTextureUsage_TextureBinding)
            peUsage |= PE_IMAGE_USAGE_SAMPLED;
        if (usage & WGPUTextureUsage_StorageBinding)
            peUsage |= PE_IMAGE_USAGE_STORAGE;
        if (usage & WGPUTextureUsage_RenderAttachment)
        {
            if (pwgpu::IsDepthStencilFormat(fmt))
                peUsage |= PE_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT;
            else
                peUsage |= PE_IMAGE_USAGE_COLOR_ATTACHMENT;
        }

        // TRANSIENT_ATTACHMENT is a hint and is not passed on: a Vulkan transient image may have attachment usages
        // only (VUID-VkImageCreateInfo-usage-00963), and zero-initialising the texture needs TRANSFER_DST.
        // ponytail: no lazily allocated memory; zero-initialise transient textures through a render pass to add it.

        if (!peUsage)
            peUsage = PE_IMAGE_USAGE_TRANSFER_SRC;

        // WebGPU §5.2 zero-init on first use; vkCmdClearColor/DepthStencilImage needs eTransferDst.
        // The Vulkan spec places no sample-count restriction on vkCmdClearColorImage, so MSAA
        // images are cleared the same way. On DX12, depth/stencil textures (including
        // Depth24PlusStencil8 whose depth plane has no copyable footprint format) also need
        // ALLOW_DEPTH_STENCIL so RecordDx12AttachmentZeroClear can zero-initialize every plane.
        const bool zeroInitViaClearImage = true;
        if (zeroInitViaClearImage)
            peUsage |= PE_IMAGE_USAGE_TRANSFER_DST;
        if (pwgpu::IsDepthStencilFormat(fmt) &&
            device->rhi &&
            device->rhi->GetApi() == PE_GRAPHICS_API_DX12)
        {
            peUsage |= PE_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT;
            if (!(usage & WGPUTextureUsage_RenderAttachment))
                imageDesc.clearColor = vec4(0.0f, 0.0f, 0.0f, 0.0f);
        }

        imageDesc.usage = peUsage;

        if (dim == WGPUTextureDimension_2D && w == h && d >= 6 && (d % 6 == 0))
            imageDesc.cubeCompatible = true;
        if (dim == WGPUTextureDimension_3D && (usage & WGPUTextureUsage_RenderAttachment))
            imageDesc.array2DCompatible = true;
        if (descriptor->viewFormatCount > 0 && descriptor->viewFormats)
            imageDesc.mutableFormat = true;

        imageDesc.name = tex->label.empty() ? std::string("wgpu_texture") : tex->label;
        std::string createError;
        try
        {
            tex->image = pe::Image::Create(imageDesc);
        }
        catch (const std::exception &e)
        {
            tex->image = nullptr;
            createError = e.what();
        }
        catch (...)
        {
            tex->image = nullptr;
            createError = "unknown exception";
        }

        if (!tex->image)
        {
            std::string msg = "wgpuDeviceCreateTexture: backing allocation failed";
            if (!createError.empty())
                msg += " (" + createError + ")";
            device->reportError(WGPUErrorType_OutOfMemory, pwgpu::ToStringView(msg));
            tex->invalid = true;
            return tex;
        }

        // Stencil8 backed by a combined depth-stencil VkFormat (Intel iGPU path):
        // pin all engine barriers to stencil-only aspect so STENCIL_*_OPTIMAL
        // layouts pass VVL with separateDepthStencilLayouts. The depth aspect is
        // unused storage.
        if (fmt == WGPUTextureFormat_Stencil8 && vkFmt != VK_FORMAT_S8_UINT)
            tex->image->SetAspectMaskOverride(PE_IMAGE_ASPECT_STENCIL);

        const bool deferRenderAttachmentInit = (usage & WGPUTextureUsage_RenderAttachment) != 0;
        if (deferRenderAttachmentInit)
        {
            pwgpu::MarkRangeUninitialized(tex,
                                          0,
                                          imageDesc.mipLevels,
                                          0,
                                          imageDesc.arrayLayers,
                                          pwgpu::AspectsForView(fmt, WGPUTextureAspect_All));
        }
        else if (zeroInitViaClearImage && device->queue && device->queue->peQueue)
        {
            device->queue->RecyclePendingSubmits();
            pe::CommandBuffer *cmd = device->queue->peQueue->AcquireCommandBuffer();
            cmd->Begin();

            std::vector<std::pair<uint32_t, uint32_t>> subresources;
            subresources.reserve(static_cast<size_t>(imageDesc.mipLevels) * imageDesc.arrayLayers);
            for (uint32_t mip = 0; mip < imageDesc.mipLevels; ++mip)
                for (uint32_t layer = 0; layer < imageDesc.arrayLayers; ++layer)
                    subresources.emplace_back(mip, layer);

            PeImageAspectFlags aspect = PE_IMAGE_ASPECT_NONE;
            if (pwgpu::IsDepthStencilFormat(fmt))
            {
                if (pwgpu::HasDepthAspect(fmt))
                    aspect |= PE_IMAGE_ASPECT_DEPTH;
                if (pwgpu::HasStencilAspect(fmt))
                    aspect |= PE_IMAGE_ASPECT_STENCIL;
            }
            else
            {
                aspect = PE_IMAGE_ASPECT_COLOR;
            }
            pwgpu::RecordZeroInitTextureSubresources(cmd, tex, subresources, aspect);

            cmd->End();
            device->queue->peQueue->Submit(1, &cmd, nullptr, nullptr);
            const uint64_t serial = device->queue->peQueue->GetSubmissionCount();
            {
                std::lock_guard<std::mutex> lock(device->queue->pendingMutex);
                device->queue->pendingSubmits.push_back({cmd, serial});
            }
            device->queue->lastSubmissionSerial.store(serial, std::memory_order_release);
            tex->lastUsageSerial.store(serial, std::memory_order_release);
        }

        return tex;
    }

    WGPUSampler wgpuDeviceCreateSampler(WGPUDevice device, WGPUSamplerDescriptor const *descriptor)
    {
        if (!DeviceCanCreate(device, descriptor, "wgpuDeviceCreateSampler", false))
            return nullptr;

        auto makeInvalid = [&](const char *what) -> WGPUSampler
        {
            if (what)
            {
                std::string msg = std::string("wgpuDeviceCreateSampler: ") + what;
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
            }
            auto *bad = new WGPUSamplerImpl();
            bad->invalid = true;
            pwgpu::RetainDevice(device);
            bad->device = device;
            if (descriptor && descriptor->label.data)
                bad->label = pwgpu::ToString(descriptor->label);
            return bad;
        };

        if (descriptor &&
            !pwgpu::ValidateChainedStruct(
                device, descriptor->nextInChain, {},
                "wgpuDeviceCreateSampler", "WGPUSamplerDescriptor"))
            return makeInvalid(nullptr);

        WGPUAddressMode addrU = WGPUAddressMode_ClampToEdge;
        WGPUAddressMode addrV = WGPUAddressMode_ClampToEdge;
        WGPUAddressMode addrW = WGPUAddressMode_ClampToEdge;
        WGPUFilterMode magF = WGPUFilterMode_Nearest;
        WGPUFilterMode minF = WGPUFilterMode_Nearest;
        WGPUMipmapFilterMode mipF = WGPUMipmapFilterMode_Nearest;
        float lodMin = 0.0f;
        float lodMax = 32.0f;
        WGPUCompareFunction cmp = WGPUCompareFunction_Undefined;
        uint16_t maxAniso = 1;

        if (descriptor)
        {
            addrU = (descriptor->addressModeU != WGPUAddressMode_Undefined)
                        ? descriptor->addressModeU
                        : WGPUAddressMode_ClampToEdge;
            addrV = (descriptor->addressModeV != WGPUAddressMode_Undefined)
                        ? descriptor->addressModeV
                        : WGPUAddressMode_ClampToEdge;
            addrW = (descriptor->addressModeW != WGPUAddressMode_Undefined)
                        ? descriptor->addressModeW
                        : WGPUAddressMode_ClampToEdge;
            magF = (descriptor->magFilter != WGPUFilterMode_Undefined)
                       ? descriptor->magFilter
                       : WGPUFilterMode_Nearest;
            minF = (descriptor->minFilter != WGPUFilterMode_Undefined)
                       ? descriptor->minFilter
                       : WGPUFilterMode_Nearest;
            mipF = (descriptor->mipmapFilter != WGPUMipmapFilterMode_Undefined)
                       ? descriptor->mipmapFilter
                       : WGPUMipmapFilterMode_Nearest;
            lodMin = descriptor->lodMinClamp;
            lodMax = descriptor->lodMaxClamp;
            cmp = descriptor->compare;
            maxAniso = descriptor->maxAnisotropy ? descriptor->maxAnisotropy : 1;
        }

        if (std::isnan(lodMin) || std::isinf(lodMin))
            return makeInvalid("lodMinClamp is non-finite");
        if (std::isnan(lodMax) || std::isinf(lodMax))
            return makeInvalid("lodMaxClamp is non-finite");
        if (lodMin < 0.0f)
            return makeInvalid("lodMinClamp must be >= 0");
        if (lodMax < lodMin)
            return makeInvalid("lodMaxClamp must be >= lodMinClamp");
        if (maxAniso < 1)
            return makeInvalid("maxAnisotropy must be >= 1");
        if (maxAniso > 1)
        {
            if (magF != WGPUFilterMode_Linear)
                return makeInvalid("maxAnisotropy > 1 requires magFilter = linear");
            if (minF != WGPUFilterMode_Linear)
                return makeInvalid("maxAnisotropy > 1 requires minFilter = linear");
            if (mipF != WGPUMipmapFilterMode_Linear)
                return makeInvalid("maxAnisotropy > 1 requires mipmapFilter = linear");
        }

        bool isComparison = (cmp != WGPUCompareFunction_Undefined);
        bool isFiltering = (magF == WGPUFilterMode_Linear ||
                            minF == WGPUFilterMode_Linear ||
                            mipF == WGPUMipmapFilterMode_Linear);

        auto *smp = new WGPUSamplerImpl();
        pwgpu::RetainDevice(device);
        smp->device = device;
        smp->addressModeU = addrU;
        smp->addressModeV = addrV;
        smp->addressModeW = addrW;
        smp->magFilter = magF;
        smp->minFilter = minF;
        smp->mipmapFilter = mipF;
        smp->lodMinClamp = lodMin;
        smp->lodMaxClamp = lodMax;
        smp->compare = cmp;
        smp->maxAnisotropy = maxAniso;
        smp->isComparison = isComparison;
        smp->isFiltering = isFiltering;
        if (descriptor && descriptor->label.data)
            smp->label = pwgpu::ToString(descriptor->label);

        auto toPeAddressMode = [](WGPUAddressMode m) -> PeSamplerAddressMode
        {
            switch (m)
            {
            case WGPUAddressMode_Repeat:
                return PE_SAMPLER_ADDRESS_MODE_REPEAT;
            case WGPUAddressMode_MirrorRepeat:
                return PE_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            case WGPUAddressMode_ClampToEdge:
            default:
                return PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            }
        };

        auto toPeFilter = [](WGPUFilterMode f) -> PeFilter
        {
            return (f == WGPUFilterMode_Linear) ? PE_FILTER_LINEAR : PE_FILTER_NEAREST;
        };

        auto toPeMipMode = [](WGPUMipmapFilterMode f) -> PeSamplerMipmapMode
        {
            return (f == WGPUMipmapFilterMode_Linear) ? PE_SAMPLER_MIPMAP_MODE_LINEAR
                                                      : PE_SAMPLER_MIPMAP_MODE_NEAREST;
        };

        auto toPeCompareOp = [](WGPUCompareFunction c) -> PeCompareOp
        {
            switch (c)
            {
            case WGPUCompareFunction_Never:
                return PE_COMPARE_OP_NEVER;
            case WGPUCompareFunction_Less:
                return PE_COMPARE_OP_LESS;
            case WGPUCompareFunction_Equal:
                return PE_COMPARE_OP_EQUAL;
            case WGPUCompareFunction_LessEqual:
                return PE_COMPARE_OP_LESS_OR_EQUAL;
            case WGPUCompareFunction_Greater:
                return PE_COMPARE_OP_GREATER;
            case WGPUCompareFunction_NotEqual:
                return PE_COMPARE_OP_NOT_EQUAL;
            case WGPUCompareFunction_GreaterEqual:
                return PE_COMPARE_OP_GREATER_OR_EQUAL;
            case WGPUCompareFunction_Always:
                return PE_COMPARE_OP_ALWAYS;
            default:
                return PE_COMPARE_OP_NEVER;
            }
        };

        if (device->rhi)
        {
            const PeGraphicsApi api = device->rhi->GetApi();
            pe::SamplerDesc sci{};
            sci.magFilter = toPeFilter(magF);
            sci.minFilter = toPeFilter(minF);
            sci.mipmapMode = toPeMipMode(mipF);
            sci.addressModeU = toPeAddressMode(addrU);
            sci.addressModeV = toPeAddressMode(addrV);
            sci.addressModeW = toPeAddressMode(addrW);
            sci.mipLodBias = 0.0f;
            sci.minLod = lodMin;
            sci.maxLod = lodMax;

            if (maxAniso > 1)
            {
                sci.anisotropyEnable = true;
                float clampedAniso = static_cast<float>(maxAniso);
                float hwMax = 16.0f;
                if (api == PE_GRAPHICS_API_VULKAN && pe::VulkanRhi::Gpu())
                {
                    VkPhysicalDeviceProperties gpuProps{};
                    vkGetPhysicalDeviceProperties(pe::VulkanRhi::Gpu(), &gpuProps);
                    hwMax = gpuProps.limits.maxSamplerAnisotropy;
                }
                if (clampedAniso > hwMax)
                    clampedAniso = hwMax;
                sci.maxAnisotropy = clampedAniso;
            }
            else
            {
                sci.anisotropyEnable = false;
                sci.maxAnisotropy = 1.0f;
            }

            if (isComparison)
            {
                sci.compareEnable = true;
                sci.compareOp = toPeCompareOp(cmp);
            }
            else
            {
                sci.compareEnable = false;
                sci.compareOp = PE_COMPARE_OP_NEVER;
            }

            sci.borderColor = PE_SAMPLER_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
            sci.unnormalizedCoordinates = false;

            const std::string samplerName = smp->label.empty() ? "wgpu_sampler" : smp->label;
            try
            {
                smp->sampler = pe::Sampler::Create(sci, samplerName);
            }
            catch (...)
            {
                smp->sampler = nullptr;
            }

            if (!smp->sampler)
            {
                device->reportError(WGPUErrorType_Internal,
                                    pwgpu::ToStringView("wgpuDeviceCreateSampler: native sampler creation failed"));
            }
        }

        return smp;
    }

    WGPUBindGroupLayout wgpuDeviceCreateBindGroupLayout(WGPUDevice device, WGPUBindGroupLayoutDescriptor const *descriptor)
    {
        if (!DeviceCanCreate(device, descriptor, "wgpuDeviceCreateBindGroupLayout", true))
            return nullptr;

        auto *bgl = new WGPUBindGroupLayoutImpl();
        pwgpu::RetainDevice(device);
        bgl->device = device;
        if (descriptor->label.data)
            bgl->label = pwgpu::ToString(descriptor->label);

        const WGPULimits &limits = device->limits;

        auto makeInvalid = [&](const char *msg) -> WGPUBindGroupLayout
        {
            if (msg)
            {
                std::string what = std::string("PhasmaWebGPU: createBindGroupLayout: ") + msg;
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(what));
            }
            bgl->invalid = true;
            return bgl;
        };

        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->nextInChain, {},
                "wgpuDeviceCreateBindGroupLayout",
                "WGPUBindGroupLayoutDescriptor"))
            return makeInvalid(nullptr);

        auto bufferProvided = [](const WGPUBufferBindingLayout &b)
        { return b.type != WGPUBufferBindingType_BindingNotUsed; };
        auto samplerProvided = [](const WGPUSamplerBindingLayout &s)
        { return s.type != WGPUSamplerBindingType_BindingNotUsed; };
        auto textureProvided = [](const WGPUTextureBindingLayout &t)
        { return t.sampleType != WGPUTextureSampleType_BindingNotUsed; };
        auto storageTexProvided = [](const WGPUStorageTextureBindingLayout &st)
        { return st.access != WGPUStorageTextureAccess_BindingNotUsed; };
        auto externalTexProvided = [](const WGPUBindGroupLayoutEntry &e)
        {
            const WGPUChainedStruct *chain = e.nextInChain;
            while (chain)
            {
                if (chain->sType == WGPUSType_ExternalTextureBindingLayout)
                    return true;
                chain = chain->next;
            }
            return false;
        };

        struct StageCounters
        {
            uint32_t uniformBuffers = 0;
            uint32_t storageBuffers = 0;
            uint32_t samplers = 0;
            uint32_t sampledTextures = 0;
            uint32_t storageTextures = 0;
        };
        StageCounters vertexCounters{}, fragmentCounters{}, computeCounters{};
        uint32_t dynamicUniformBuffers = 0;
        uint32_t dynamicStorageBuffers = 0;

        std::unordered_set<uint32_t> seenBindings;

        if (descriptor->entryCount > 0 && !descriptor->entries)
            return makeInvalid("entryCount > 0 but entries is null");

        bgl->entries.reserve(descriptor->entryCount);

        for (size_t i = 0; i < descriptor->entryCount; ++i)
        {
            const WGPUBindGroupLayoutEntry &src = descriptor->entries[i];

            if (!pwgpu::ValidateChainedStruct(
                    device, src.nextInChain,
                    {WGPUSType_ExternalTextureBindingLayout},
                    "wgpuDeviceCreateBindGroupLayout",
                    "WGPUBindGroupLayoutEntry"))
                return makeInvalid(nullptr);

            if (!seenBindings.insert(src.binding).second)
                return makeInvalid("duplicate binding index");
            if (src.binding >= limits.maxBindingsPerBindGroup)
                return makeInvalid("binding index >= maxBindingsPerBindGroup");

            const uint32_t validStages = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment | WGPUShaderStage_Compute;
            if (src.visibility & ~validStages)
                return makeInvalid("visibility contains invalid stage bits");

            bool hasBuf = bufferProvided(src.buffer);
            bool hasSamp = samplerProvided(src.sampler);
            bool hasTex = textureProvided(src.texture);
            bool hasStorTex = storageTexProvided(src.storageTexture);
            bool hasExtTex = externalTexProvided(src);

            int memberCount = (int)hasBuf + (int)hasSamp + (int)hasTex + (int)hasStorTex + (int)hasExtTex;
            if (memberCount != 1)
                return makeInvalid("exactly one of buffer/sampler/texture/storageTexture/externalTexture must be provided");

            if (hasBuf && !pwgpu::ValidateChainedStruct(
                              device, src.buffer.nextInChain, {},
                              "wgpuDeviceCreateBindGroupLayout",
                              "WGPUBufferBindingLayout"))
                return makeInvalid(nullptr);
            if (hasSamp && !pwgpu::ValidateChainedStruct(
                               device, src.sampler.nextInChain, {},
                               "wgpuDeviceCreateBindGroupLayout",
                               "WGPUSamplerBindingLayout"))
                return makeInvalid(nullptr);
            if (hasTex && !pwgpu::ValidateChainedStruct(
                              device, src.texture.nextInChain, {},
                              "wgpuDeviceCreateBindGroupLayout",
                              "WGPUTextureBindingLayout"))
                return makeInvalid(nullptr);
            if (hasStorTex && !pwgpu::ValidateChainedStruct(
                                  device, src.storageTexture.nextInChain, {},
                                  "wgpuDeviceCreateBindGroupLayout",
                                  "WGPUStorageTextureBindingLayout"))
                return makeInvalid(nullptr);

            WGPUBindGroupLayoutEntryResolved resolved{};
            resolved.binding = src.binding;
            resolved.visibility = src.visibility;

            if (hasBuf)
            {
                resolved.buffer = src.buffer;
                if (resolved.buffer.type == WGPUBufferBindingType_Undefined)
                    resolved.buffer.type = WGPUBufferBindingType_Uniform;

                if (resolved.buffer.type != WGPUBufferBindingType_Uniform &&
                    resolved.buffer.type != WGPUBufferBindingType_Storage &&
                    resolved.buffer.type != WGPUBufferBindingType_ReadOnlyStorage)
                    return makeInvalid("invalid buffer binding type");

                if (src.visibility & WGPUShaderStage_Vertex)
                {
                    if (resolved.buffer.type != WGPUBufferBindingType_Uniform &&
                        resolved.buffer.type != WGPUBufferBindingType_ReadOnlyStorage)
                        return makeInvalid("VERTEX stage requires buffer type uniform or read-only-storage");
                }

                if (resolved.buffer.hasDynamicOffset)
                {
                    if (resolved.buffer.type == WGPUBufferBindingType_Uniform)
                        dynamicUniformBuffers++;
                    else
                        dynamicStorageBuffers++;
                }

                if (src.visibility & WGPUShaderStage_Vertex)
                {
                    if (resolved.buffer.type == WGPUBufferBindingType_Uniform)
                        vertexCounters.uniformBuffers++;
                    else
                        vertexCounters.storageBuffers++;
                }
                if (src.visibility & WGPUShaderStage_Fragment)
                {
                    if (resolved.buffer.type == WGPUBufferBindingType_Uniform)
                        fragmentCounters.uniformBuffers++;
                    else
                        fragmentCounters.storageBuffers++;
                }
                if (src.visibility & WGPUShaderStage_Compute)
                {
                    if (resolved.buffer.type == WGPUBufferBindingType_Uniform)
                        computeCounters.uniformBuffers++;
                    else
                        computeCounters.storageBuffers++;
                }
            }
            else if (hasSamp)
            {
                resolved.sampler = src.sampler;
                if (resolved.sampler.type == WGPUSamplerBindingType_Undefined)
                    resolved.sampler.type = WGPUSamplerBindingType_Filtering;

                if (resolved.sampler.type != WGPUSamplerBindingType_Filtering &&
                    resolved.sampler.type != WGPUSamplerBindingType_NonFiltering &&
                    resolved.sampler.type != WGPUSamplerBindingType_Comparison)
                    return makeInvalid("invalid sampler binding type");

                if (src.visibility & WGPUShaderStage_Vertex)
                    vertexCounters.samplers++;
                if (src.visibility & WGPUShaderStage_Fragment)
                    fragmentCounters.samplers++;
                if (src.visibility & WGPUShaderStage_Compute)
                    computeCounters.samplers++;
            }
            else if (hasTex)
            {
                resolved.texture = src.texture;
                if (resolved.texture.sampleType == WGPUTextureSampleType_Undefined)
                    resolved.texture.sampleType = WGPUTextureSampleType_Float;
                if (resolved.texture.viewDimension == WGPUTextureViewDimension_Undefined)
                    resolved.texture.viewDimension = WGPUTextureViewDimension_2D;

                switch (resolved.texture.sampleType)
                {
                case WGPUTextureSampleType_Float:
                case WGPUTextureSampleType_UnfilterableFloat:
                case WGPUTextureSampleType_Depth:
                case WGPUTextureSampleType_Sint:
                case WGPUTextureSampleType_Uint:
                    break;
                default:
                    return makeInvalid("invalid texture sampleType");
                }

                switch (resolved.texture.viewDimension)
                {
                case WGPUTextureViewDimension_1D:
                case WGPUTextureViewDimension_2D:
                case WGPUTextureViewDimension_2DArray:
                case WGPUTextureViewDimension_Cube:
                case WGPUTextureViewDimension_CubeArray:
                case WGPUTextureViewDimension_3D:
                    break;
                default:
                    return makeInvalid("invalid texture viewDimension");
                }

                if (resolved.texture.multisampled)
                {
                    if (resolved.texture.viewDimension != WGPUTextureViewDimension_2D)
                        return makeInvalid("multisampled texture binding must have viewDimension = 2d");
                    if (resolved.texture.sampleType == WGPUTextureSampleType_Float)
                        return makeInvalid("multisampled texture binding must not have sampleType = float");
                }

                if (src.visibility & WGPUShaderStage_Vertex)
                    vertexCounters.sampledTextures++;
                if (src.visibility & WGPUShaderStage_Fragment)
                    fragmentCounters.sampledTextures++;
                if (src.visibility & WGPUShaderStage_Compute)
                    computeCounters.sampledTextures++;
            }
            else if (hasStorTex)
            {
                resolved.storageTexture = src.storageTexture;
                if (resolved.storageTexture.access == WGPUStorageTextureAccess_Undefined)
                    resolved.storageTexture.access = WGPUStorageTextureAccess_WriteOnly;
                if (resolved.storageTexture.viewDimension == WGPUTextureViewDimension_Undefined)
                    resolved.storageTexture.viewDimension = WGPUTextureViewDimension_2D;

                if (resolved.storageTexture.access != WGPUStorageTextureAccess_WriteOnly &&
                    resolved.storageTexture.access != WGPUStorageTextureAccess_ReadOnly &&
                    resolved.storageTexture.access != WGPUStorageTextureAccess_ReadWrite)
                    return makeInvalid("invalid storageTexture access");

                switch (resolved.storageTexture.viewDimension)
                {
                case WGPUTextureViewDimension_1D:
                case WGPUTextureViewDimension_2D:
                case WGPUTextureViewDimension_2DArray:
                case WGPUTextureViewDimension_3D:
                    break;
                case WGPUTextureViewDimension_Cube:
                case WGPUTextureViewDimension_CubeArray:
                    return makeInvalid("storageTexture viewDimension must not be cube or cube-array");
                default:
                    return makeInvalid("invalid storageTexture viewDimension");
                }

                {
                    const bool tier1Bgl =
                        DeviceHasFeature(device, WGPUFeatureName_TextureFormatsTier1);
                    if (!pwgpu::SupportsStorageBinding(resolved.storageTexture.format) &&
                        !(tier1Bgl &&
                          pwgpu::SupportsStorageBindingTier1(resolved.storageTexture.format)))
                        return makeInvalid(
                            "storageTexture format does not support storage binding");
                    if (resolved.storageTexture.format == WGPUTextureFormat_BGRA8Unorm &&
                        !DeviceHasFeature(device, WGPUFeatureName_BGRA8UnormStorage))
                        return makeInvalid(
                            "bgra8unorm storage texture requires BGRA8UnormStorage feature");
                }

                if (resolved.storageTexture.format == WGPUTextureFormat_BGRA8Unorm &&
                    resolved.storageTexture.access != WGPUStorageTextureAccess_WriteOnly)
                    return makeInvalid("bgra8unorm storage texture requires write-only access");

                if (resolved.storageTexture.access == WGPUStorageTextureAccess_ReadWrite)
                {
                    auto fmt = resolved.storageTexture.format;
                    const bool tier2Rw =
                        DeviceHasFeature(device, WGPUFeatureName_TextureFormatsTier2);
                    const bool coreRw = fmt == WGPUTextureFormat_R32Uint ||
                                        fmt == WGPUTextureFormat_R32Sint ||
                                        fmt == WGPUTextureFormat_R32Float;
                    if (!coreRw && !(tier2Rw && pwgpu::SupportsReadWriteStorageTier2(fmt)))
                        return makeInvalid("storageTexture format does not support read-write access");
                }

                if ((src.visibility & WGPUShaderStage_Vertex) &&
                    resolved.storageTexture.access != WGPUStorageTextureAccess_ReadOnly)
                    return makeInvalid("VERTEX stage requires storageTexture access = read-only");

                if (src.visibility & WGPUShaderStage_Vertex)
                    vertexCounters.storageTextures++;
                if (src.visibility & WGPUShaderStage_Fragment)
                    fragmentCounters.storageTextures++;
                if (src.visibility & WGPUShaderStage_Compute)
                    computeCounters.storageTextures++;
            }
            else if (hasExtTex)
            {
                resolved.hasExternalTexture = true;
                if (src.visibility & WGPUShaderStage_Vertex)
                {
                    vertexCounters.sampledTextures += 4;
                    vertexCounters.samplers++;
                    vertexCounters.uniformBuffers++;
                }
                if (src.visibility & WGPUShaderStage_Fragment)
                {
                    fragmentCounters.sampledTextures += 4;
                    fragmentCounters.samplers++;
                    fragmentCounters.uniformBuffers++;
                }
                if (src.visibility & WGPUShaderStage_Compute)
                {
                    computeCounters.sampledTextures += 4;
                    computeCounters.samplers++;
                    computeCounters.uniformBuffers++;
                }
            }

            bgl->entries.push_back(resolved);
        }

        if (vertexCounters.uniformBuffers > limits.maxUniformBuffersPerShaderStage)
            return makeInvalid("vertex stage exceeds maxUniformBuffersPerShaderStage");
        if (vertexCounters.storageBuffers > limits.maxStorageBuffersPerShaderStage)
            return makeInvalid("vertex stage exceeds maxStorageBuffersPerShaderStage");
        if (vertexCounters.samplers > limits.maxSamplersPerShaderStage)
            return makeInvalid("vertex stage exceeds maxSamplersPerShaderStage");
        if (vertexCounters.sampledTextures > limits.maxSampledTexturesPerShaderStage)
            return makeInvalid("vertex stage exceeds maxSampledTexturesPerShaderStage");
        if (vertexCounters.storageTextures > limits.maxStorageTexturesPerShaderStage)
            return makeInvalid("vertex stage exceeds maxStorageTexturesPerShaderStage");

        if (fragmentCounters.uniformBuffers > limits.maxUniformBuffersPerShaderStage)
            return makeInvalid("fragment stage exceeds maxUniformBuffersPerShaderStage");
        if (fragmentCounters.storageBuffers > limits.maxStorageBuffersPerShaderStage)
            return makeInvalid("fragment stage exceeds maxStorageBuffersPerShaderStage");
        if (fragmentCounters.samplers > limits.maxSamplersPerShaderStage)
            return makeInvalid("fragment stage exceeds maxSamplersPerShaderStage");
        if (fragmentCounters.sampledTextures > limits.maxSampledTexturesPerShaderStage)
            return makeInvalid("fragment stage exceeds maxSampledTexturesPerShaderStage");
        if (fragmentCounters.storageTextures > limits.maxStorageTexturesPerShaderStage)
            return makeInvalid("fragment stage exceeds maxStorageTexturesPerShaderStage");
        if (computeCounters.uniformBuffers > limits.maxUniformBuffersPerShaderStage)
            return makeInvalid("compute stage exceeds maxUniformBuffersPerShaderStage");
        if (computeCounters.storageBuffers > limits.maxStorageBuffersPerShaderStage)
            return makeInvalid("compute stage exceeds maxStorageBuffersPerShaderStage");
        if (computeCounters.samplers > limits.maxSamplersPerShaderStage)
            return makeInvalid("compute stage exceeds maxSamplersPerShaderStage");
        if (computeCounters.sampledTextures > limits.maxSampledTexturesPerShaderStage)
            return makeInvalid("compute stage exceeds maxSampledTexturesPerShaderStage");
        if (computeCounters.storageTextures > limits.maxStorageTexturesPerShaderStage)
            return makeInvalid("compute stage exceeds maxStorageTexturesPerShaderStage");

        if (dynamicUniformBuffers > limits.maxDynamicUniformBuffersPerPipelineLayout)
            return makeInvalid("exceeds maxDynamicUniformBuffersPerPipelineLayout");
        if (dynamicStorageBuffers > limits.maxDynamicStorageBuffersPerPipelineLayout)
            return makeInvalid("exceeds maxDynamicStorageBuffersPerPipelineLayout");

        bgl->dynamicOffsetCount = dynamicUniformBuffers + dynamicStorageBuffers;

        auto wgpuVisToStage = [](WGPUShaderStage vis) -> PeShaderStageFlags
        {
            PeShaderStageFlags f{};
            if (vis & WGPUShaderStage_Vertex)
                f |= PE_SHADER_STAGE_VERTEX;
            if (vis & WGPUShaderStage_Fragment)
                f |= PE_SHADER_STAGE_FRAGMENT;
            if (vis & WGPUShaderStage_Compute)
                f |= PE_SHADER_STAGE_COMPUTE;
            return f;
        };

        PeShaderStageFlags combinedStages{};
        std::vector<pe::DescriptorBindingInfo> bindings;
        bindings.reserve(bgl->entries.size());

        for (const auto &entry : bgl->entries)
        {
            pe::DescriptorBindingInfo info{};
            info.binding = entry.binding;
            info.count = 1;
            combinedStages |= wgpuVisToStage(entry.visibility);

            if (entry.buffer.type != WGPUBufferBindingType_BindingNotUsed)
            {
                switch (entry.buffer.type)
                {
                case WGPUBufferBindingType_Uniform:
                    info.type = entry.buffer.hasDynamicOffset
                                    ? PE_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC
                                    : PE_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                    break;
                case WGPUBufferBindingType_Storage:
                    info.type = entry.buffer.hasDynamicOffset
                                    ? PE_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC
                                    : PE_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    break;
                case WGPUBufferBindingType_ReadOnlyStorage:
                    if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12)
                    {
                        info.type = entry.buffer.hasDynamicOffset
                                        ? PE_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC
                                        : PE_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    }
                    else
                    {
                        info.type = entry.buffer.hasDynamicOffset
                                        ? PE_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC
                                        : PE_DESCRIPTOR_TYPE_STRUCTURED_BUFFER;
                    }
                    break;
                default:
                    break;
                }
            }
            else if (entry.sampler.type != WGPUSamplerBindingType_BindingNotUsed)
            {
                info.type = PE_DESCRIPTOR_TYPE_SAMPLER;
            }
            else if (entry.texture.sampleType != WGPUTextureSampleType_BindingNotUsed ||
                     entry.hasExternalTexture)
            {
                // A texture_external bound to a GPUTextureView is one plane; the
                // WGSL bridge emits it as texture_2d<f32>.
                info.type = PE_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                info.imageLayout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
            else if (entry.storageTexture.access != WGPUStorageTextureAccess_BindingNotUsed)
            {
                info.type = PE_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                info.imageLayout = PE_IMAGE_LAYOUT_GENERAL;
            }

            pwgpu::ApplyDx12WebGPURegisterRemap(info);
            bindings.push_back(info);
        }

        bgl->bindingInfos = bindings;
        bgl->stage = combinedStages;

        if (!bindings.empty())
        {
            bgl->layout = pe::DescriptorLayout::Create(
                bindings, combinedStages,
                bgl->label.empty() ? "wgpu_bgl" : bgl->label);
            pwgpu::CreateDescriptorBufferLayout(bgl);
        }

        return bgl;
    }

    WGPUBindGroup wgpuDeviceCreateBindGroup(WGPUDevice device, WGPUBindGroupDescriptor const *descriptor)
    {
        if (!DeviceCanCreate(device, descriptor, "wgpuDeviceCreateBindGroup", true))
            return nullptr;

        auto *bg = new WGPUBindGroupImpl();
        pwgpu::RetainDevice(device);
        bg->device = device;
        if (descriptor->label.data)
            bg->label = pwgpu::ToString(descriptor->label);

        auto makeInvalid = [&](const char *msg) -> WGPUBindGroup
        {
            if (msg)
            {
                std::string what = std::string("PhasmaWebGPU: createBindGroup: ") + msg;
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(what));
            }
            bg->invalid = true;
            return bg;
        };

        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->nextInChain, {},
                "wgpuDeviceCreateBindGroup", "WGPUBindGroupDescriptor"))
            return makeInvalid(nullptr);

        if (!descriptor->layout)
            return makeInvalid("layout is null");
        if (descriptor->layout->invalid)
            return makeInvalid("layout is invalid");
        if (descriptor->layout->device != device)
            return makeInvalid("layout device mismatch");

        bg->layout = descriptor->layout;
        wgpuBindGroupLayoutAddRef(bg->layout);

        const auto &layoutEntries = descriptor->layout->entries;

        if (descriptor->entryCount != layoutEntries.size())
            return makeInvalid("entryCount does not match layout entry count");

        std::unordered_map<uint32_t, const WGPUBindGroupLayoutEntryResolved *> layoutMap;
        for (const auto &le : layoutEntries)
            layoutMap[le.binding] = &le;

        // Spec §10.3.2 createBindGroup texture-binding validation: the
        // texture.textureBindingViewDimension == textureView.dimension check is
        // gated on `Assert this.[[device]].[[features]] does not contain
        // "core-features-and-limits"`. In core mode the check must NOT fire.
        bool hasCoreFeaturesAndLimits = false;
        for (auto f : device->features)
        {
            if (f == WGPUFeatureName_CoreFeaturesAndLimits)
            {
                hasCoreFeaturesAndLimits = true;
                break;
            }
        }

        // §3.3: a destroyed resource is a queue.submit() error, not a createBindGroup one, so it only
        // marks the bind group invalid after every createBindGroup check has passed.
        bool destroyedResource = false;

        if (descriptor->entryCount > 0 && !descriptor->entries)
            return makeInvalid("entryCount > 0 but entries is null");

        std::unordered_set<uint32_t> seenBindings;
        for (size_t i = 0; i < descriptor->entryCount; ++i)
        {
            const WGPUBindGroupEntry &entry = descriptor->entries[i];

            if (!pwgpu::ValidateChainedStruct(
                    device, entry.nextInChain,
                    {WGPUSType_ExternalTextureBindingEntry},
                    "wgpuDeviceCreateBindGroup", "WGPUBindGroupEntry"))
                return makeInvalid(nullptr);

            if (!seenBindings.insert(entry.binding).second)
                return makeInvalid("duplicate entry binding");

            auto it = layoutMap.find(entry.binding);
            if (it == layoutMap.end())
                return makeInvalid("entry binding has no corresponding layout entry");

            const WGPUBindGroupLayoutEntryResolved &le = *it->second;

            const bool hasBuf = (entry.buffer != nullptr);
            const bool hasSamp = (entry.sampler != nullptr);
            const bool hasTexView = (entry.textureView != nullptr);
            const WGPUExternalTextureBindingEntry *extEntry = GetExternalTextureBindingEntry(entry);
            const bool hasExtTex = (extEntry != nullptr && extEntry->externalTexture != nullptr);
            const int resourceCount =
                static_cast<int>(hasBuf) +
                static_cast<int>(hasSamp) +
                static_cast<int>(hasTexView) +
                static_cast<int>(hasExtTex);
            if (resourceCount != 1)
                return makeInvalid("bind group entry must set exactly one resource");

            if (le.buffer.type != WGPUBufferBindingType_BindingNotUsed)
            {

                if (!hasBuf)
                    return makeInvalid("layout expects buffer but entry has no buffer");
                WGPUBufferImpl *buf = entry.buffer;
                if (!buf)
                    return makeInvalid("buffer resource is null");
                if (buf->invalid)
                    return makeInvalid("buffer resource is invalid");
                if (buf->device != device)
                    return makeInvalid("buffer resource device mismatch");
                if (buf->internalState.load(std::memory_order_acquire) == BufferInternalState::Destroyed)
                    destroyedResource = true;

                {
                    uint64_t offset = entry.offset;
                    uint64_t size = entry.size;
                    if (size == WGPU_WHOLE_SIZE)
                    {
                        if (offset > buf->size)
                            return makeInvalid("buffer binding offset exceeds buffer size");
                        size = buf->size - offset;
                    }

                    if (size == 0)
                        return makeInvalid("buffer binding size is zero");
                    if (offset > buf->size || size > buf->size - offset)
                        return makeInvalid("buffer binding range exceeds buffer size");

                    if (le.buffer.minBindingSize > 0 && size < le.buffer.minBindingSize)
                        return makeInvalid("buffer binding size < layout minBindingSize");

                    const WGPULimits &limits = device->limits;
                    if (le.buffer.type == WGPUBufferBindingType_Uniform)
                    {
                        if (!(buf->usage & WGPUBufferUsage_Uniform))
                            return makeInvalid("buffer missing UNIFORM usage for uniform binding");
                        if (size > limits.maxUniformBufferBindingSize)
                            return makeInvalid("buffer binding size exceeds maxUniformBufferBindingSize");
                        if (limits.minUniformBufferOffsetAlignment > 0 &&
                            (offset % limits.minUniformBufferOffsetAlignment) != 0)
                            return makeInvalid("buffer binding offset not aligned to minUniformBufferOffsetAlignment");
                    }
                    else
                    {
                        if (!(buf->usage & WGPUBufferUsage_Storage))
                            return makeInvalid("buffer missing STORAGE usage for storage binding");
                        if (size > limits.maxStorageBufferBindingSize)
                            return makeInvalid("buffer binding size exceeds maxStorageBufferBindingSize");
                        if ((size % 4) != 0)
                            return makeInvalid("storage buffer binding size must be a multiple of 4");
                        if (limits.minStorageBufferOffsetAlignment > 0 &&
                            (offset % limits.minStorageBufferOffsetAlignment) != 0)
                            return makeInvalid("buffer binding offset not aligned to minStorageBufferOffsetAlignment");
                    }

                    bg->boundBufferSizes[entry.binding] = size;
                }
            }
            else if (le.sampler.type != WGPUSamplerBindingType_BindingNotUsed)
            {

                if (!hasSamp)
                    return makeInvalid("layout expects sampler but entry has no sampler");
                WGPUSamplerImpl *smp = entry.sampler;
                if (!SamplerUsableOnDevice(smp, device))
                {
                    if (!smp)
                        return makeInvalid("sampler resource is null");
                    if (smp->device != device)
                        return makeInvalid("sampler resource device mismatch");
                    return makeInvalid("sampler resource is invalid");
                }

                switch (le.sampler.type)
                {
                case WGPUSamplerBindingType_Filtering:
                    if (smp->isComparison)
                        return makeInvalid("filtering sampler binding requires non-comparison sampler");
                    break;
                case WGPUSamplerBindingType_NonFiltering:
                    if (smp->isFiltering || smp->isComparison)
                        return makeInvalid("non-filtering sampler binding requires non-filtering non-comparison sampler");
                    break;
                case WGPUSamplerBindingType_Comparison:
                    if (!smp->isComparison)
                        return makeInvalid("comparison sampler binding requires comparison sampler");
                    break;
                default:
                    break;
                }
            }
            else if (le.texture.sampleType != WGPUTextureSampleType_BindingNotUsed)
            {

                if (!hasTexView)
                    return makeInvalid("layout expects texture but entry has no textureView");
                WGPUTextureViewImpl *tv = entry.textureView;
                if (!tv || !tv->texture)
                    return makeInvalid("texture resource is null");
                if (tv->texture->invalid)
                    return makeInvalid("texture resource is invalid");

                // A destroyed texture's native views are released, so only its recorded state is checked.
                const bool destroyed = tv->texture->destroyed;
                if (destroyed)
                    destroyedResource = true;

                if (tv->texture->device != device)
                    return makeInvalid("texture resource device mismatch");

                if (tv->dimension != le.texture.viewDimension)
                    return makeInvalid("textureView dimension does not match layout");

                // Spec §10.3.2: the textureBindingViewDimension equality check
                // is asserted only when the device does NOT advertise the
                // "core-features-and-limits" feature (compatibility mode). In
                // core mode the textureView.dimension may differ from the
                // texture's defaulted textureBindingViewDimension.
                if (!hasCoreFeaturesAndLimits &&
                    tv->texture->textureBindingViewDimension !=
                        WGPUTextureViewDimension_Undefined &&
                    tv->texture->textureBindingViewDimension != tv->dimension)
                    return makeInvalid(
                        "textureView dimension does not match texture's "
                        "textureBindingViewDimension");

                if (!(tv->usage & WGPUTextureUsage_TextureBinding))
                    return makeInvalid("textureView missing TEXTURE_BINDING usage");
                if (!destroyed && !pwgpu::TextureBindingImageView(tv))
                    return makeInvalid("textureView native TEXTURE_BINDING view is invalid");

                if (le.texture.multisampled)
                {
                    if (tv->texture->sampleCount <= 1)
                        return makeInvalid("layout requires multisampled but texture sampleCount is 1");
                }
                else
                {
                    if (tv->texture->sampleCount > 1)
                        return makeInvalid("layout requires non-multisampled but texture sampleCount > 1");
                }

                {
                    const WGPUTextureFormat fmt = tv->format;
                    const WGPUTextureSampleType st = le.texture.sampleType;

                    auto isDepth = pwgpu::IsDepthStencilFormat(fmt) && pwgpu::HasDepthAspect(fmt);
                    auto isStencilOnly = fmt == WGPUTextureFormat_Stencil8;
                    auto is32BitFloat = (fmt == WGPUTextureFormat_R32Float ||
                                         fmt == WGPUTextureFormat_RG32Float ||
                                         fmt == WGPUTextureFormat_RGBA32Float);
                    auto isSint = (fmt == WGPUTextureFormat_R8Sint || fmt == WGPUTextureFormat_RG8Sint ||
                                   fmt == WGPUTextureFormat_RGBA8Sint || fmt == WGPUTextureFormat_R16Sint ||
                                   fmt == WGPUTextureFormat_RG16Sint || fmt == WGPUTextureFormat_RGBA16Sint ||
                                   fmt == WGPUTextureFormat_R32Sint || fmt == WGPUTextureFormat_RG32Sint ||
                                   fmt == WGPUTextureFormat_RGBA32Sint);
                    auto isUint = (fmt == WGPUTextureFormat_R8Uint || fmt == WGPUTextureFormat_RG8Uint ||
                                   fmt == WGPUTextureFormat_RGBA8Uint || fmt == WGPUTextureFormat_R16Uint ||
                                   fmt == WGPUTextureFormat_RG16Uint || fmt == WGPUTextureFormat_RGBA16Uint ||
                                   fmt == WGPUTextureFormat_R32Uint || fmt == WGPUTextureFormat_RG32Uint ||
                                   fmt == WGPUTextureFormat_RGBA32Uint || fmt == WGPUTextureFormat_RGB10A2Uint);

                    bool float32Filterable = false;
                    if (device)
                    {
                        for (auto f : device->features)
                            if (f == WGPUFeatureName_Float32Filterable)
                            {
                                float32Filterable = true;
                                break;
                            }
                    }

                    bool ok = false;
                    if (isDepth)
                        ok = (st == WGPUTextureSampleType_Depth ||
                              st == WGPUTextureSampleType_UnfilterableFloat);
                    else if (isStencilOnly)
                        ok = (st == WGPUTextureSampleType_Uint);
                    else if (isSint)
                        ok = (st == WGPUTextureSampleType_Sint);
                    else if (isUint)
                        ok = (st == WGPUTextureSampleType_Uint);
                    else if (is32BitFloat)
                        ok = (st == WGPUTextureSampleType_UnfilterableFloat ||
                              (st == WGPUTextureSampleType_Float && float32Filterable));
                    else
                        ok = (st == WGPUTextureSampleType_Float ||
                              st == WGPUTextureSampleType_UnfilterableFloat);

                    if (!ok)
                        return makeInvalid("textureView format is not compatible with layout sampleType");
                }
            }
            else if (le.storageTexture.access != WGPUStorageTextureAccess_BindingNotUsed)
            {

                if (!hasTexView)
                    return makeInvalid("layout expects storageTexture but entry has no textureView");
                WGPUTextureViewImpl *tv = entry.textureView;
                if (!tv || !tv->texture)
                    return makeInvalid("storageTexture resource is null");
                if (tv->texture->invalid)
                    return makeInvalid("storageTexture resource is invalid");

                // A destroyed texture's native views are released, so only its recorded state is checked.
                const bool destroyed = tv->texture->destroyed;
                if (destroyed)
                    destroyedResource = true;

                if (tv->texture->device != device)
                    return makeInvalid("storageTexture resource device mismatch");

                if (tv->dimension != le.storageTexture.viewDimension)
                    return makeInvalid("storageTexture view dimension does not match layout");

                if (tv->format != le.storageTexture.format)
                    return makeInvalid("storageTexture view format does not match layout");

                if (!(tv->usage & WGPUTextureUsage_StorageBinding))
                    return makeInvalid("textureView missing STORAGE_BINDING usage");
                if (!destroyed && !pwgpu::StorageBindingImageView(tv))
                    return makeInvalid("textureView native STORAGE_BINDING view is invalid");

                if (tv->mipLevelCount != 1)
                    return makeInvalid("storageTexture view must have mipLevelCount = 1");

                if (tv->hasNonIdentitySwizzle)
                    return makeInvalid("storageTexture view swizzle must be rgba");
            }
            else if (le.hasExternalTexture)
            {
                WGPUTextureViewImpl *tv = nullptr;
                const char *validationError =
                    ValidateExternalTextureBindingResource(device, entry, tv, destroyedResource);
                if (validationError)
                    return makeInvalid(validationError);
            }
        }

        // Compatibility mode (feature "core-features-and-limits" absent):
        // every bound GPUTextureView must cover the full array range of its texture.
        if (!hasCoreFeaturesAndLimits)
        {
            for (size_t i = 0; i < descriptor->entryCount; ++i)
            {
                const WGPUBindGroupEntry &entry = descriptor->entries[i];
                WGPUTextureViewImpl *tv = ResolveExternalTextureView(entry);
                if (!tv || !tv->texture)
                    continue;
                if (tv->baseArrayLayer != 0)
                    return makeInvalid(
                        "compatibility mode requires textureView baseArrayLayer = 0");
                if (tv->arrayLayerCount != tv->texture->size.depthOrArrayLayers)
                    return makeInvalid(
                        "compatibility mode requires textureView arrayLayerCount to "
                        "equal texture's depthOrArrayLayers");
            }
        }

        if (destroyedResource)
        {
            bg->invalidFromDestroyedResource = true;
            return makeInvalid(nullptr);
        }

        bool descriptorBufferWritesOk = true;
        if (descriptor->layout->descriptorBufferLayout != 0)
        {
            if (!pwgpu::AllocateDescriptorBufferSlice(
                    device,
                    descriptor->layout->descriptorBufferLayoutSize,
                    bg->descriptorBufferOffset,
                    bg->descriptorBufferSize))
            {
                device->reportError(
                    WGPUErrorType_OutOfMemory,
                    pwgpu::ToStringView("wgpuDeviceCreateBindGroup: descriptor buffer allocation failed"));
                bg->invalid = true;
                return bg;
            }
            bg->descriptorBufferValid = true;
            auto *base = static_cast<uint8_t *>(device->descriptorBuffer.buffer->Data());
            std::memset(base + bg->descriptorBufferOffset, 0,
                        static_cast<size_t>(bg->descriptorBufferSize));
        }

        // Keep the classic descriptor set even when a descriptor-buffer slice is
        // materialized; the same bind group may be rebound through a classic
        // pipeline layout later in its lifetime. On DX12, defer pe::Descriptor
        // allocation until bind time so idle bind groups do not pin 1,028-slot
        // shader-visible tables across long sessions.
        if (descriptor->layout->layout && !descriptor->layout->bindingInfos.empty())
        {
            const bool deferDx12Descriptor =
                pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12;
            if (!deferDx12Descriptor)
            {
                if (device->queue)
                {
                    device->queue->RecyclePendingSubmits();
                    device->ReclaimCompletedDeferredResources();
                }

                bg->descriptor = pe::Descriptor::Create(
                    descriptor->layout->bindingInfos,
                    descriptor->layout->stage,
                    false,
                    bg->label.empty() ? "wgpu_bg" : bg->label);
            }

            for (size_t i = 0; i < descriptor->entryCount; ++i)
            {
                const WGPUBindGroupEntry &entry = descriptor->entries[i];
                auto it = layoutMap.find(entry.binding);
                if (it == layoutMap.end())
                    continue;
                const WGPUBindGroupLayoutEntryResolved &le = *it->second;

                if (le.buffer.type != WGPUBufferBindingType_BindingNotUsed && entry.buffer)
                {
                    uint64_t offset = entry.offset;
                    uint64_t size = entry.size;
                    if (size == WGPU_WHOLE_SIZE)
                        size = entry.buffer->size - offset;
                    if (bg->descriptor && entry.buffer->peBuffer)
                        bg->descriptor->SetBuffer(entry.binding, entry.buffer->peBuffer, offset, size);
                    if (deferDx12Descriptor)
                    {
                        WGPUBindGroupImpl::Dx12DescriptorEntry de{};
                        de.kind = WGPUBindGroupImpl::Dx12DescriptorEntry::Kind::Buffer;
                        de.binding = entry.binding;
                        de.buffer = entry.buffer;
                        de.offset = offset;
                        de.size = size;
                        bg->dx12Entries.push_back(de);
                    }
                    if (bg->descriptorBufferValid)
                        descriptorBufferWritesOk &=
                            WriteDescriptorBufferBinding(bg, le, entry);
                    pwgpu::BufferUsageKind bufKind = pwgpu::BufferUsageKind::None;
                    switch (le.buffer.type)
                    {
                    case WGPUBufferBindingType_Uniform:
                        bufKind = pwgpu::BufferUsageKind::Constant;
                        break;
                    case WGPUBufferBindingType_Storage:
                        bufKind = pwgpu::BufferUsageKind::Storage;
                        break;
                    case WGPUBufferBindingType_ReadOnlyStorage:
                        bufKind = pwgpu::BufferUsageKind::StorageRead;
                        break;
                    default:
                        break;
                    }
                    wgpuBufferAddRef(entry.buffer);
                    bg->bufferUses.push_back({entry.buffer, bufKind});
                    if (le.buffer.hasDynamicOffset)
                        bg->dynamicBindings.push_back({entry.binding, entry.buffer, offset, size});
                }
                else if (le.sampler.type != WGPUSamplerBindingType_BindingNotUsed && entry.sampler)
                {
                    wgpuSamplerAddRef(entry.sampler);
                    bg->retainedSamplers.push_back(entry.sampler);
                    if (bg->descriptor && entry.sampler->sampler)
                        bg->descriptor->SetSampler(entry.binding, entry.sampler->sampler);
                    if (deferDx12Descriptor)
                    {
                        WGPUBindGroupImpl::Dx12DescriptorEntry de{};
                        de.kind = WGPUBindGroupImpl::Dx12DescriptorEntry::Kind::Sampler;
                        de.binding = entry.binding;
                        de.sampler = entry.sampler;
                        bg->dx12Entries.push_back(de);
                    }
                    if (bg->descriptorBufferValid)
                        descriptorBufferWritesOk &=
                            WriteDescriptorBufferBinding(bg, le, entry);
                }
                else if (le.texture.sampleType != WGPUTextureSampleType_BindingNotUsed ||
                         le.hasExternalTexture)
                {
                    const WGPUExternalTextureBindingEntry *extEntry =
                        le.hasExternalTexture ? GetExternalTextureBindingEntry(entry) : nullptr;
                    WGPUExternalTextureImpl *et =
                        extEntry ? extEntry->externalTexture : nullptr;
                    WGPUTextureViewImpl *tv = et ? et->view : entry.textureView;

                    if (tv)
                    {
                        if (bg->descriptor)
                        {
                            if (pe::ImageView *nativeView = pwgpu::TextureBindingImageView(tv))
                                bg->descriptor->SetImageView(entry.binding, nativeView);
                        }
                        if (deferDx12Descriptor)
                        {
                            WGPUBindGroupImpl::Dx12DescriptorEntry de{};
                            de.kind = WGPUBindGroupImpl::Dx12DescriptorEntry::Kind::SampledTextureView;
                            de.binding = entry.binding;
                            de.textureView = tv;
                            bg->dx12Entries.push_back(de);
                        }
                        if (bg->descriptorBufferValid)
                            descriptorBufferWritesOk &=
                                WriteDescriptorBufferBinding(bg, le, entry);
                        wgpuTextureViewAddRef(tv);
                        bg->textureUses.push_back({tv, pwgpu::SubresourceUsageKind::Sampled});
                    }

                    if (et)
                    {
                        wgpuExternalTextureAddRef(et);
                        bg->retainedExternalTextures.push_back(et);
                    }
                }
                else if (le.storageTexture.access != WGPUStorageTextureAccess_BindingNotUsed && entry.textureView)
                {
                    if (bg->descriptor)
                    {
                        if (pe::ImageView *nativeView = pwgpu::StorageBindingImageView(entry.textureView))
                            bg->descriptor->SetImageView(entry.binding, nativeView);
                    }
                    if (deferDx12Descriptor)
                    {
                        WGPUBindGroupImpl::Dx12DescriptorEntry de{};
                        de.kind = WGPUBindGroupImpl::Dx12DescriptorEntry::Kind::StorageTextureView;
                        de.binding = entry.binding;
                        de.textureView = entry.textureView;
                        bg->dx12Entries.push_back(de);
                    }
                    if (bg->descriptorBufferValid)
                        descriptorBufferWritesOk &=
                            WriteDescriptorBufferBinding(bg, le, entry);
                    auto kind = (le.storageTexture.access == WGPUStorageTextureAccess_ReadOnly)
                                    ? pwgpu::SubresourceUsageKind::ReadOnlyStorage
                                : (le.storageTexture.access == WGPUStorageTextureAccess_ReadWrite)
                                    ? pwgpu::SubresourceUsageKind::ReadWriteStorage
                                    : pwgpu::SubresourceUsageKind::WriteOnlyStorage;
                    wgpuTextureViewAddRef(entry.textureView);
                    bg->textureUses.push_back({entry.textureView, kind});
                }
            }

            if (bg->descriptor)
                bg->descriptor->Update();
        }

        if (bg->descriptorBufferValid)
        {
            if (descriptorBufferWritesOk)
            {
                device->descriptorBuffer.buffer->Flush(
                    static_cast<size_t>(bg->descriptorBufferSize),
                    static_cast<size_t>(bg->descriptorBufferOffset));
            }
            else
            {
                device->reportError(
                    WGPUErrorType_Internal,
                    pwgpu::ToStringView("wgpuDeviceCreateBindGroup: descriptor buffer materialization failed"));
                pwgpu::FreeDescriptorBufferSlice(device,
                                                 bg->descriptorBufferOffset,
                                                 bg->descriptorBufferSize);
                bg->descriptorBufferValid = false;
                bg->descriptorBufferOffset = 0;
                bg->descriptorBufferSize = 0;
                bg->invalid = true;
            }
        }

        std::sort(bg->dynamicBindings.begin(), bg->dynamicBindings.end(),
                  [](const WGPUBindGroupImpl::DynamicBinding &a,
                     const WGPUBindGroupImpl::DynamicBinding &b)
                  { return a.binding < b.binding; });

        return bg;
    }

    WGPUPipelineLayout wgpuDeviceCreatePipelineLayout(WGPUDevice device, WGPUPipelineLayoutDescriptor const *descriptor)
    {
        if (!DeviceCanCreate(device, descriptor, "wgpuDeviceCreatePipelineLayout", true))
            return nullptr;

        auto *pl = new WGPUPipelineLayoutImpl();
        pwgpu::RetainDevice(device);
        pl->device = device;
        if (descriptor->label.data)
            pl->label = pwgpu::ToString(descriptor->label);

        const WGPULimits &limits = device->limits;

        auto makeInvalid = [&](const char *msg) -> WGPUPipelineLayout
        {
            if (msg)
            {
                std::string what = std::string("PhasmaWebGPU: createPipelineLayout: ") + msg;
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(what));
            }
            pl->invalid = true;
            return pl;
        };

        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->nextInChain, {},
                "wgpuDeviceCreatePipelineLayout",
                "WGPUPipelineLayoutDescriptor"))
            return makeInvalid(nullptr);

        if (descriptor->bindGroupLayoutCount > limits.maxBindGroups)
            return makeInvalid("bindGroupLayoutCount exceeds maxBindGroups");
        if ((descriptor->immediateSize % 4) != 0)
            return makeInvalid("immediateSize must be a multiple of 4");
        if (descriptor->immediateSize > limits.maxImmediateSize)
            return makeInvalid("immediateSize exceeds maxImmediateSize");

        struct StageCounters
        {
            uint32_t uniformBuffers = 0;
            uint32_t storageBuffers = 0;
            uint32_t samplers = 0;
            uint32_t sampledTextures = 0;
            uint32_t storageTextures = 0;
        };
        StageCounters vertexCounters{}, fragmentCounters{}, computeCounters{};
        uint32_t dynamicUniformBuffers = 0;
        uint32_t dynamicStorageBuffers = 0;

        if (descriptor->bindGroupLayoutCount > 0 && !descriptor->bindGroupLayouts)
            return makeInvalid("bindGroupLayoutCount > 0 but bindGroupLayouts is null");

        pl->bindGroupLayouts.resize(descriptor->bindGroupLayoutCount, nullptr);

        for (size_t i = 0; i < descriptor->bindGroupLayoutCount; ++i)
        {
            WGPUBindGroupLayout bglHandle = descriptor->bindGroupLayouts[i];
            if (!bglHandle)
                continue;

            if (!BindGroupLayoutUsableOnDevice(bglHandle, device))
            {
                if (!bglHandle)
                    continue;
                if (bglHandle->device != device)
                    return makeInvalid("bind group layout device mismatch");
                return makeInvalid("one of the bind group layouts is invalid");
            }

            if (bglHandle->exclusivePipeline != nullptr)
                return makeInvalid("bind group layout has a non-null exclusivePipeline");

            // §10.2.6 getBindGroupLayout must always return a non-null BGL.
            // Store every supplied BGL (including those with no entries — they
            // are treated as "null" layouts in compat checks per §10.2.7 but
            // must still be retrievable via pipeline.getBindGroupLayout(i)).
            pl->bindGroupLayouts[i] = bglHandle;
            wgpuBindGroupLayoutAddRef(bglHandle);

            if (bglHandle->entries.empty())
                continue;

            for (const auto &entry : bglHandle->entries)
            {
                bool hasBuf = (entry.buffer.type != WGPUBufferBindingType_BindingNotUsed);
                bool hasSamp = (entry.sampler.type != WGPUSamplerBindingType_BindingNotUsed);
                bool hasTex = (entry.texture.sampleType != WGPUTextureSampleType_BindingNotUsed);
                bool hasStorTex = (entry.storageTexture.access != WGPUStorageTextureAccess_BindingNotUsed);
                bool hasExtTex = entry.hasExternalTexture;

                if (hasBuf && entry.buffer.hasDynamicOffset)
                {
                    if (entry.buffer.type == WGPUBufferBindingType_Uniform)
                        dynamicUniformBuffers++;
                    else
                        dynamicStorageBuffers++;
                }

                auto accumulate = [&](StageCounters &c)
                {
                    if (hasBuf)
                    {
                        if (entry.buffer.type == WGPUBufferBindingType_Uniform)
                            c.uniformBuffers++;
                        else
                            c.storageBuffers++;
                    }
                    else if (hasSamp)
                        c.samplers++;
                    else if (hasTex)
                        c.sampledTextures++;
                    else if (hasStorTex)
                        c.storageTextures++;
                    else if (hasExtTex)
                    {
                        c.sampledTextures += 4;
                        c.samplers++;
                        c.uniformBuffers++;
                    }
                };

                if (entry.visibility & WGPUShaderStage_Vertex)
                    accumulate(vertexCounters);
                if (entry.visibility & WGPUShaderStage_Fragment)
                    accumulate(fragmentCounters);
                if (entry.visibility & WGPUShaderStage_Compute)
                    accumulate(computeCounters);
            }
        }

        if (vertexCounters.uniformBuffers > limits.maxUniformBuffersPerShaderStage)
            return makeInvalid("combined vertex stage exceeds maxUniformBuffersPerShaderStage");
        if (vertexCounters.storageBuffers > limits.maxStorageBuffersPerShaderStage)
            return makeInvalid("combined vertex stage exceeds maxStorageBuffersPerShaderStage");
        if (vertexCounters.samplers > limits.maxSamplersPerShaderStage)
            return makeInvalid("combined vertex stage exceeds maxSamplersPerShaderStage");
        if (vertexCounters.sampledTextures > limits.maxSampledTexturesPerShaderStage)
            return makeInvalid("combined vertex stage exceeds maxSampledTexturesPerShaderStage");
        if (vertexCounters.storageTextures > limits.maxStorageTexturesPerShaderStage)
            return makeInvalid("combined vertex stage exceeds maxStorageTexturesPerShaderStage");

        if (fragmentCounters.uniformBuffers > limits.maxUniformBuffersPerShaderStage)
            return makeInvalid("combined fragment stage exceeds maxUniformBuffersPerShaderStage");
        if (fragmentCounters.storageBuffers > limits.maxStorageBuffersPerShaderStage)
            return makeInvalid("combined fragment stage exceeds maxStorageBuffersPerShaderStage");
        if (fragmentCounters.samplers > limits.maxSamplersPerShaderStage)
            return makeInvalid("combined fragment stage exceeds maxSamplersPerShaderStage");
        if (fragmentCounters.sampledTextures > limits.maxSampledTexturesPerShaderStage)
            return makeInvalid("combined fragment stage exceeds maxSampledTexturesPerShaderStage");
        if (fragmentCounters.storageTextures > limits.maxStorageTexturesPerShaderStage)
            return makeInvalid("combined fragment stage exceeds maxStorageTexturesPerShaderStage");

        if (computeCounters.uniformBuffers > limits.maxUniformBuffersPerShaderStage)
            return makeInvalid("combined compute stage exceeds maxUniformBuffersPerShaderStage");
        if (computeCounters.storageBuffers > limits.maxStorageBuffersPerShaderStage)
            return makeInvalid("combined compute stage exceeds maxStorageBuffersPerShaderStage");
        if (computeCounters.samplers > limits.maxSamplersPerShaderStage)
            return makeInvalid("combined compute stage exceeds maxSamplersPerShaderStage");
        if (computeCounters.sampledTextures > limits.maxSampledTexturesPerShaderStage)
            return makeInvalid("combined compute stage exceeds maxSampledTexturesPerShaderStage");
        if (computeCounters.storageTextures > limits.maxStorageTexturesPerShaderStage)
            return makeInvalid("combined compute stage exceeds maxStorageTexturesPerShaderStage");

        if (dynamicUniformBuffers > limits.maxDynamicUniformBuffersPerPipelineLayout)
            return makeInvalid("exceeds maxDynamicUniformBuffersPerPipelineLayout");
        if (dynamicStorageBuffers > limits.maxDynamicStorageBuffersPerPipelineLayout)
            return makeInvalid("exceeds maxDynamicStorageBuffersPerPipelineLayout");

        pl->immediateSize = descriptor->immediateSize;
        if (!pwgpu::CreateWebGPUPipelineLayoutBackend(pl))
            return makeInvalid("native pipeline layout creation failed");

        return pl;
    }

    WGPUShaderModule wgpuDeviceCreateShaderModule(WGPUDevice device, WGPUShaderModuleDescriptor const *descriptor)
    {
        if (!DeviceCanCreate(device, descriptor, "wgpuDeviceCreateShaderModule", true))
            return nullptr;

        auto *sm = new WGPUShaderModuleImpl();
        sm->device = device;
        device->refCount.fetch_add(1, std::memory_order_relaxed);
        if (descriptor->label.data)
            sm->label = pwgpu::ToString(descriptor->label);

        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->nextInChain,
                {WGPUSType_ShaderSourceSPIRV, WGPUSType_ShaderSourceWGSL},
                "wgpuDeviceCreateShaderModule",
                "WGPUShaderModuleDescriptor"))
        {
            sm->invalid = true;
            WGPUCompilationMessageStorage msg;
            msg.type = WGPUCompilationMessageType_Error;
            msg.message = "Unknown chained sType on WGPUShaderModuleDescriptor";
            sm->compilationMessages.push_back(std::move(msg));
            return sm;
        }

        auto *spirvDesc = pwgpu::FindChained<WGPUShaderSourceSPIRV>(
            descriptor->nextInChain, WGPUSType_ShaderSourceSPIRV);
        auto *wgslDesc = pwgpu::FindChained<WGPUShaderSourceWGSL>(
            descriptor->nextInChain, WGPUSType_ShaderSourceWGSL);

        if (!spirvDesc && !wgslDesc)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("wgpuDeviceCreateShaderModule: "
                                                    "descriptor chain must contain WGPUShaderSourceSPIRV "
                                                    "or WGPUShaderSourceWGSL"));
            sm->invalid = true;
            WGPUCompilationMessageStorage msg;
            msg.type = WGPUCompilationMessageType_Error;
            msg.message = "No shader source provided in descriptor chain";
            sm->compilationMessages.push_back(std::move(msg));
            return sm;
        }

        if (spirvDesc && wgslDesc)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("wgpuDeviceCreateShaderModule: "
                                                    "descriptor chain contains both SPIR-V and WGSL sources; "
                                                    "exactly one is required"));
            sm->invalid = true;
            WGPUCompilationMessageStorage msg;
            msg.type = WGPUCompilationMessageType_Error;
            msg.message = "Both SPIR-V and WGSL sources provided; exactly one required";
            sm->compilationMessages.push_back(std::move(msg));
            return sm;
        }

        if (wgslDesc)
        {
#if defined(PE_WEBGPU_WGSL) && PE_WEBGPU_WGSL
            if (const char *extension = MissingWgslExtensionFeature(device, pwgpu::ToString(wgslDesc->code)))
            {
                WGPUCompilationMessageStorage msg;
                msg.type = WGPUCompilationMessageType_Error;
                msg.message = std::string("enable ") + extension +
                              ": the device was created without the feature this extension requires";
                sm->compilationMessages.push_back(std::move(msg));
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("wgpuDeviceCreateShaderModule: "
                                                        "WGSL extension not enabled on the device"));
                sm->invalid = true;
                return sm;
            }

            auto compiled = pwgpu::Wgsl::Compile(wgslDesc->code);
            const uint32_t *spirv = compiled.spirv();
            const size_t spirvWordCount = compiled.spirvWordCount();

            sm->wgslSource = pwgpu::ToString(wgslDesc->code);
            pwgpu::Wgsl::PopulateReflectionMeta(sm, compiled);
            // Surface naga's parse/validate warnings (e.g. unknown
            // @diagnostic(...) rule names) on the success path so
            // getCompilationInfo() returns them — the failure-only
            // ConvertMessages call below handles the error case.
            pwgpu::Wgsl::ConvertMessages(compiled, sm->compilationMessages);
            const bool hasCompilationError = HasCompilationError(sm->compilationMessages);

            if (spirv && spirvWordCount > 0)
            {
                sm->spirv.assign(spirv, spirv + spirvWordCount);
            }
            else if (!hasCompilationError && sm->reflection.present)
            {
                // Module-level SPIR-V emit failed (typically a divergent
                // override expression like `override cx: u32 = 1u/cu` with
                // default cu=0u, or a valid no-entry-point validation module
                // with declarations that Naga cannot lower to SPIR-V) but
                // parse+validate succeeded. Accept the shader module: pipeline
                // creation rebakes WGSL-sourced modules with EP scope before
                // actual Vulkan shader-module creation.
            }
            else
            {
                if (sm->compilationMessages.empty())
                {
                    WGPUCompilationMessageStorage msg;
                    msg.type = WGPUCompilationMessageType_Error;
                    msg.message = "WGSL compilation failed";
                    sm->compilationMessages.push_back(std::move(msg));
                }
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("wgpuDeviceCreateShaderModule: "
                                                        "WGSL compilation failed"));
                sm->invalid = true;
                return sm;
            }
            return sm;
#else
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("wgpuDeviceCreateShaderModule: "
                                                    "WGSL not supported (PE_WEBGPU_WGSL=OFF)"));
            sm->invalid = true;
            WGPUCompilationMessageStorage msg;
            msg.type = WGPUCompilationMessageType_Error;
            msg.message = "WGSL shader source not supported by this build";
            sm->compilationMessages.push_back(std::move(msg));
            return sm;
#endif
        }

        if (!spirvDesc->code || spirvDesc->codeSize == 0)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("wgpuDeviceCreateShaderModule: "
                                                    "SPIR-V code is null or empty"));
            sm->invalid = true;
            WGPUCompilationMessageStorage msg;
            msg.type = WGPUCompilationMessageType_Error;
            msg.message = "SPIR-V code is null or empty";
            sm->compilationMessages.push_back(std::move(msg));
            return sm;
        }

        if (spirvDesc->codeSize < 5 || spirvDesc->code[0] != 0x07230203u)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("wgpuDeviceCreateShaderModule: "
                                                    "invalid SPIR-V: bad magic number or too short"));
            sm->invalid = true;
            WGPUCompilationMessageStorage msg;
            msg.type = WGPUCompilationMessageType_Error;
            msg.message = "Invalid SPIR-V: bad magic number or module too short";
            sm->compilationMessages.push_back(std::move(msg));
            return sm;
        }

        sm->spirv.assign(spirvDesc->code, spirvDesc->code + spirvDesc->codeSize);
        pwgpu::ParseSpirvEntryPoints(sm->spirv.data(), sm->spirv.size(), sm->entryPoints);

        return sm;
    }

    // ======================================================================
    // ======================================================================

    static WGPUComputePipeline MakeInvalidComputePipeline(WGPUDevice device,
                                                          const char *label,
                                                          bool internalError = false)
    {
        auto *cp = new WGPUComputePipelineImpl();
        cp->device = device;
        cp->invalid = true;
        cp->internalError = internalError;
        if (label)
            cp->label = label;
        pwgpu::RetainDevice(device);
        return cp;
    }

    static WGPURenderPipeline MakeInvalidRenderPipeline(WGPUDevice device,
                                                        const char *label,
                                                        bool internalError = false)
    {
        auto *rp = new WGPURenderPipelineImpl();
        rp->device = device;
        rp->invalid = true;
        rp->internalError = internalError;
        if (label)
            rp->label = label;
        pwgpu::RetainDevice(device);
        return rp;
    }

    // Validate GPUPrimitiveState (§10.3.2)
    static bool ValidatePrimitiveState(WGPUDevice device,
                                       const WGPUPrimitiveState &prim)
    {
        auto topo = prim.topology;
        if (topo == WGPUPrimitiveTopology(0))
            topo = WGPUPrimitiveTopology_TriangleList;

        if (!pwgpu::IsStripTopology(topo) && prim.stripIndexFormat != WGPUIndexFormat_Undefined)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: stripIndexFormat must not be set for non-strip topologies"));
            return false;
        }

        if (prim.unclippedDepth && !DeviceHasFeature(device, WGPUFeatureName_DepthClipControl))
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: unclippedDepth requires depth-clip-control feature"));
            return false;
        }

        return true;
    }

    // Validate GPUMultisampleState (§10.3.3)
    static bool ValidateMultisampleState(WGPUDevice device,
                                         const WGPUMultisampleState &ms)
    {
        if (ms.count != 1 && ms.count != 4)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: multisample.count must be 1 or 4"));
            return false;
        }
        if (ms.alphaToCoverageEnabled && ms.count <= 1)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: alphaToCoverage requires count > 1"));
            return false;
        }
        return true;
    }

    // Validate GPUDepthStencilState (§10.3.6)
    static bool ValidateDepthStencilState(WGPUDevice device,
                                          const WGPUDepthStencilState &ds,
                                          WGPUPrimitiveTopology topology)
    {
        if (!pwgpu::IsDepthStencilFormat(ds.format))
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: depthStencil.format must be a depth-stencil format"));
            return false;
        }

        if (ds.format == WGPUTextureFormat_Depth32FloatStencil8 &&
            !DeviceHasFeature(device, WGPUFeatureName_Depth32FloatStencil8))
        {
            device->reportError(
                WGPUErrorType_Validation,
                pwgpu::ToStringView(
                    "createRenderPipeline: depth32float-stencil8 requires depth32float-stencil8 feature"));
            return false;
        }

        bool hasDepth = pwgpu::HasDepthAspect(ds.format);
        bool hasStencil = pwgpu::HasStencilAspect(ds.format);

        // If depthWriteEnabled or depthCompare != always, format must have depth
        if ((ds.depthWriteEnabled == WGPUOptionalBool_True ||
             (ds.depthCompare != WGPUCompareFunction_Undefined && ds.depthCompare != WGPUCompareFunction_Always)) &&
            !hasDepth)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: depthWrite/depthCompare used but format has no depth"));
            return false;
        }

        // Stencil front/back non-default requires stencil component
        auto isDefaultStencil = [](const WGPUStencilFaceState &s)
        {
            return (s.compare == WGPUCompareFunction_Always || s.compare == WGPUCompareFunction_Undefined) &&
                   (s.failOp == WGPUStencilOperation_Keep || s.failOp == WGPUStencilOperation(0)) &&
                   (s.depthFailOp == WGPUStencilOperation_Keep || s.depthFailOp == WGPUStencilOperation(0)) &&
                   (s.passOp == WGPUStencilOperation_Keep || s.passOp == WGPUStencilOperation(0));
        };

        if ((!isDefaultStencil(ds.stencilFront) || !isDefaultStencil(ds.stencilBack)) && !hasStencil)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: stencil ops used but format has no stencil"));
            return false;
        }

        // If format has depth, depthWriteEnabled must be provided
        if (hasDepth && ds.depthWriteEnabled == WGPUOptionalBool_Undefined)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: depthWriteEnabled must be provided when format has depth"));
            return false;
        }

        // If format has depth, depthCompare must be provided when depthWrite or stencil ops need it
        if (hasDepth)
        {
            bool needsCompare = (ds.depthWriteEnabled == WGPUOptionalBool_True) ||
                                (ds.stencilFront.depthFailOp != WGPUStencilOperation_Keep && ds.stencilFront.depthFailOp != WGPUStencilOperation(0)) ||
                                (ds.stencilBack.depthFailOp != WGPUStencilOperation_Keep && ds.stencilBack.depthFailOp != WGPUStencilOperation(0));
            if (needsCompare && ds.depthCompare == WGPUCompareFunction_Undefined)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: depthCompare must be provided"));
                return false;
            }
        }

        // Depth bias restrictions for point/line topologies
        auto topo = topology;
        if (topo == WGPUPrimitiveTopology(0))
            topo = WGPUPrimitiveTopology_TriangleList;
        if (pwgpu::IsLineOrPointTopology(topo))
        {
            if (ds.depthBias != 0 || ds.depthBiasSlopeScale != 0.0f || ds.depthBiasClamp != 0.0f)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: depthBias must be 0 for point/line topologies"));
                return false;
            }
        }

        return true;
    }

    // Validate GPUBlendComponent (§10.3.5.1)
    static bool ValidateBlendComponent(WGPUDevice device,
                                       const WGPUBlendComponent &comp)
    {
        auto op = comp.operation;
        if (op == WGPUBlendOperation(0))
            op = WGPUBlendOperation_Add;
        auto src = comp.srcFactor;
        if (src == WGPUBlendFactor(0))
            src = WGPUBlendFactor_One;
        auto dst = comp.dstFactor;
        if (dst == WGPUBlendFactor(0))
            dst = WGPUBlendFactor_Zero;

        if (op == WGPUBlendOperation_Min || op == WGPUBlendOperation_Max)
        {
            if (src != WGPUBlendFactor_One || dst != WGPUBlendFactor_One)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: min/max blend op requires srcFactor=one and dstFactor=one"));
                return false;
            }
        }

        // Dual-source blend factors require the feature
        auto isDualSrc = [](WGPUBlendFactor f)
        {
            return f == WGPUBlendFactor_Src1 || f == WGPUBlendFactor_OneMinusSrc1 ||
                   f == WGPUBlendFactor_Src1Alpha || f == WGPUBlendFactor_OneMinusSrc1Alpha;
        };
        if (isDualSrc(src) || isDualSrc(dst))
        {
            if (!DeviceHasFeature(device, WGPUFeatureName_DualSourceBlending))
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: dual-source blend factors require dual-source-blending feature"));
                return false;
            }
        }
        return true;
    }

    // Validate vertex buffer layout (§10.3.7)
    static bool ValidateVertexBufferLayout(WGPUDevice device,
                                           const WGPUVertexBufferLayout &buf,
                                           std::set<uint32_t> &usedLocations)
    {
        if (buf.stepMode != WGPUVertexStepMode_Undefined &&
            buf.stepMode != WGPUVertexStepMode_Vertex &&
            buf.stepMode != WGPUVertexStepMode_Instance)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: invalid vertex buffer stepMode"));
            return false;
        }

        if (buf.attributeCount > 0 && !buf.attributes)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: attributeCount > 0 but attributes is null"));
            return false;
        }

        const auto &limits = device->limits;
        if (buf.arrayStride > limits.maxVertexBufferArrayStride)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: arrayStride exceeds maxVertexBufferArrayStride"));
            return false;
        }
        if (buf.arrayStride % 4 != 0)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: arrayStride must be a multiple of 4"));
            return false;
        }

        for (size_t i = 0; i < buf.attributeCount; ++i)
        {
            const auto &attr = buf.attributes[i];
            uint32_t byteSize = pwgpu::VertexFormatByteSize(attr.format);
            if (byteSize == 0)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: invalid vertex format"));
                return false;
            }

            if (buf.arrayStride == 0)
            {
                if (byteSize > limits.maxVertexBufferArrayStride ||
                    attr.offset > limits.maxVertexBufferArrayStride - byteSize)
                {
                    device->reportError(WGPUErrorType_Validation,
                                        pwgpu::ToStringView("createRenderPipeline: attribute exceeds maxVertexBufferArrayStride (zero stride)"));
                    return false;
                }
            }
            else
            {
                if (byteSize > buf.arrayStride ||
                    attr.offset > buf.arrayStride - byteSize)
                {
                    device->reportError(WGPUErrorType_Validation,
                                        pwgpu::ToStringView("createRenderPipeline: attribute offset+size exceeds arrayStride"));
                    return false;
                }
            }

            uint32_t minAlign = (std::min)(byteSize, 4u);
            if (attr.offset % minAlign != 0)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: attribute offset alignment violation"));
                return false;
            }

            if (attr.shaderLocation >= limits.maxVertexAttributes)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: shaderLocation >= maxVertexAttributes"));
                return false;
            }

            if (!usedLocations.insert(attr.shaderLocation).second)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: duplicate vertex attribute shaderLocation"));
                return false;
            }
        }
        return true;
    }

    // ======================================================================
    // ======================================================================

    WGPUComputePipeline wgpuDeviceCreateComputePipeline(WGPUDevice device, WGPUComputePipelineDescriptor const *descriptor)
    {
        if (!DeviceCanCreate(device, descriptor, "wgpuDeviceCreateComputePipeline", true))
            return nullptr;

        const char *labelStr = descriptor->label.data ? descriptor->label.data : nullptr;

        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->nextInChain, {},
                "wgpuDeviceCreateComputePipeline",
                "WGPUComputePipelineDescriptor"))
            return MakeInvalidComputePipeline(device, labelStr);

        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->compute.nextInChain, {},
                "wgpuDeviceCreateComputePipeline",
                "WGPUComputeState"))
            return MakeInvalidComputePipeline(device, labelStr);

        auto *pipeLayout = reinterpret_cast<WGPUPipelineLayoutImpl *>(descriptor->layout);
        const bool autoLayout = (pipeLayout == nullptr);
        if (!autoLayout)
        {
            if (pipeLayout->invalid)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createComputePipeline: layout is invalid"));
                return MakeInvalidComputePipeline(device, labelStr);
            }
            if (pipeLayout->device != device)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createComputePipeline: layout device mismatch"));
                return MakeInvalidComputePipeline(device, labelStr);
            }
        }

        auto *shaderModule = descriptor->compute.module;
        if (!shaderModule)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createComputePipeline: compute.module is null"));
            return MakeInvalidComputePipeline(device, labelStr);
        }
        if (shaderModule->invalid)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createComputePipeline: compute.module is invalid"));
            return MakeInvalidComputePipeline(device, labelStr);
        }
        // WGSL modules whose initial module-level emit failed (divergent
        // override default) carry empty sm->spirv but recoverable wgslSource.
        // BakeStageSpirvWithConstants will rebake EP-scoped below; only fail
        // here when there's no source at all to recover from.
        if (shaderModule->spirv.empty() && shaderModule->wgslSource.empty())
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createComputePipeline: compute.module has no SPIR-V code"));
            return MakeInvalidComputePipeline(device, labelStr);
        }
        if (shaderModule->device != device)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createComputePipeline: compute.module device mismatch"));
            return MakeInvalidComputePipeline(device, labelStr);
        }

        // SPIR-V ExecutionModel: GLCompute = 5.
        constexpr uint32_t kExecCompute = 5;
        const bool entryPointProvided = descriptor->compute.entryPoint.data != nullptr;

        std::string entryPointName;
        if (entryPointProvided)
        {
            entryPointName = pwgpu::ToString(descriptor->compute.entryPoint);
            bool found = false;
            for (auto &ep : shaderModule->entryPoints)
            {
                if (ep.executionModel == kExecCompute && ep.name == entryPointName)
                {
                    found = true;
                    break;
                }
            }
            if (!found)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createComputePipeline: compute.entryPoint "
                                                        "does not name a compute entry point in the shader module"));
                return MakeInvalidComputePipeline(device, labelStr);
            }
        }
        else
        {
            int computeCount = 0;
            for (auto &ep : shaderModule->entryPoints)
            {
                if (ep.executionModel == kExecCompute)
                {
                    ++computeCount;
                    entryPointName = ep.name;
                }
            }
            if (computeCount == 0)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createComputePipeline: shader module "
                                                        "has no compute entry point"));
                return MakeInvalidComputePipeline(device, labelStr);
            }
            if (computeCount > 1)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createComputePipeline: compute.entryPoint "
                                                        "omitted but shader module has multiple compute entry points"));
                return MakeInvalidComputePipeline(device, labelStr);
            }
        }

        {
            std::string constErr = ValidateStageConstants(
                shaderModule, "compute", entryPointName,
                descriptor->compute.constantCount,
                descriptor->compute.constants);
            if (!constErr.empty())
            {
                device->reportError(
                    WGPUErrorType_Validation,
                    pwgpu::ToStringView("createComputePipeline: " + constErr));
                return MakeInvalidComputePipeline(device, labelStr);
            }
        }

        bool hasSubgroupSizeAttr = false;
        uint32_t requiredSubgroupSize = 0;
        if (shaderModule->reflection.present)
        {
            for (const auto &ep : shaderModule->reflection.entryPoints)
            {
                if (ep.name == entryPointName && ep.stage == "compute")
                {
                    hasSubgroupSizeAttr = ep.hasSubgroupSizeAttr;
                    requiredSubgroupSize = ep.requiredSubgroupSize;
                    break;
                }
            }
        }

        const bool forceSubgroupBake = hasSubgroupSizeAttr && requiredSubgroupSize == 0;
        uint32_t bakedSubgroupSize = 0;

        std::vector<uint32_t> computeBakedSpirv;
        const std::vector<uint32_t> *computeSpirv = &shaderModule->spirv;
        if (!BakeStageSpirvWithConstants(device, "createComputePipeline", "compute",
                                         shaderModule, entryPointName,
                                         descriptor->compute.constantCount,
                                         descriptor->compute.constants,
                                         computeBakedSpirv,
                                         forceSubgroupBake,
                                         hasSubgroupSizeAttr ? &bakedSubgroupSize : nullptr))
            return MakeInvalidComputePipeline(device, labelStr);
        if (!computeBakedSpirv.empty())
        {
            computeSpirv = &computeBakedSpirv;
            if (hasSubgroupSizeAttr)
                requiredSubgroupSize = bakedSubgroupSize;
        }

        if (hasSubgroupSizeAttr || requiredSubgroupSize > 0)
        {
            if (!DeviceHasFeature(device, WGPUFeatureName_SubgroupSizeControl))
            {
                device->reportError(
                    WGPUErrorType_Validation,
                    pwgpu::ToStringView(
                        "createComputePipeline: @subgroup_size requires subgroup-size-control feature"));
                return MakeInvalidComputePipeline(device, labelStr);
            }

            const bool isPowerOfTwo =
                requiredSubgroupSize != 0 &&
                (requiredSubgroupSize & (requiredSubgroupSize - 1u)) == 0;
            const bool inRange =
                requiredSubgroupSize >= device->adapterSubgroupMinSize &&
                requiredSubgroupSize <= device->adapterSubgroupMaxSize;
            if (!isPowerOfTwo || !inRange)
            {
                device->reportError(
                    WGPUErrorType_Validation,
                    pwgpu::ToStringView(
                        "createComputePipeline: @subgroup_size must be a power of two within "
                        "[subgroupMinSize, subgroupMaxSize]"));
                return MakeInvalidComputePipeline(device, labelStr);
            }
        }

        PipelineImmediates immediates;
        immediates.Add(shaderModule, entryPointName);
        if (const std::string immediateErr = immediates.Validate(device, pipeLayout); !immediateErr.empty())
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createComputePipeline: " + immediateErr));
            return MakeInvalidComputePipeline(device, labelStr);
        }

        std::vector<pwgpu::ShaderMinBufferBinding> shaderMinBufferSizes;
        if (autoLayout)
        {
            std::vector<pwgpu::AutoLayoutStageInput> stages(1);
            stages[0].spirv = computeSpirv;
            stages[0].entryPoint = entryPointName;
            stages[0].executionModel = kExecCompute;
            stages[0].visibility = WGPUShaderStage_Compute;
            std::set<pwgpu::BindingKey> csUsedAuto;
            std::set<std::string> csUsedNamesAuto;
            std::set<pwgpu::BindingResourceKey> csUsedResourcesAuto;
            pwgpu::BindingTextureFormatMap csStorageFormatsAuto;
            AttachReflectionToStage(stages[0], shaderModule, csUsedAuto, csUsedNamesAuto,
                                    csUsedResourcesAuto, csStorageFormatsAuto, entryPointName);
            std::string errMsg;
            pipeLayout = pwgpu::BuildAutoPipelineLayout(
                device, stages, immediates.LayoutSize(), errMsg, &shaderMinBufferSizes);
            if (!pipeLayout)
            {
                std::string full = "createComputePipeline: " + errMsg;
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(full));
                return MakeInvalidComputePipeline(device, labelStr);
            }
        }
        else
        {
            // Validate layout-shader binding compatibility (visibility, type, presence).
            std::vector<pwgpu::LayoutCompatStageInput> compatStages(1);
            compatStages[0].spirv = computeSpirv;
            compatStages[0].entryPoint = entryPointName;
            compatStages[0].executionModel = kExecCompute;
            compatStages[0].stage = WGPUShaderStage_Compute;
            std::set<pwgpu::BindingKey> csUsed, csCmp;
            std::set<std::string> csUsedNames;
            std::set<pwgpu::BindingResourceKey> csUsedResources;
            pwgpu::BindingTextureFormatMap csStorageFormats;
            AttachReflectionToStage(compatStages[0], shaderModule, csUsed, csUsedNames,
                                    csUsedResources, csStorageFormats, csCmp, entryPointName);
            std::string compatErr =
                pwgpu::ValidateExplicitLayoutCompat(pipeLayout, compatStages, &shaderMinBufferSizes);
            if (!compatErr.empty())
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createComputePipeline: " + compatErr));
                return MakeInvalidComputePipeline(device, labelStr);
            }
            std::string pairErr = pwgpu::ValidateTextureSamplerPairs(*computeSpirv, pipeLayout);
            if (!pairErr.empty())
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createComputePipeline: " + pairErr));
                return MakeInvalidComputePipeline(device, labelStr);
            }
        }

        // Validate workgroup size limits from SPIR-V (§10.3 compute).
        uint64_t pipelineWorkgroupInvocations = 1;
        {
            pwgpu::ComputeWorkgroupInfo wgInfo{};
            std::string wgErr;
            if (pwgpu::GetComputeWorkgroupInfo(*computeSpirv, entryPointName, wgInfo, wgErr))
            {
                const auto &lim = device->limits;
                bool wgFail = false;
                std::string wgFailMsg;
                if (wgInfo.sizeX > lim.maxComputeWorkgroupSizeX)
                {
                    wgFail = true;
                    wgFailMsg = "createComputePipeline: workgroup_size X exceeds maxComputeWorkgroupSizeX";
                }
                else if (wgInfo.sizeY > lim.maxComputeWorkgroupSizeY)
                {
                    wgFail = true;
                    wgFailMsg = "createComputePipeline: workgroup_size Y exceeds maxComputeWorkgroupSizeY";
                }
                else if (wgInfo.sizeZ > lim.maxComputeWorkgroupSizeZ)
                {
                    wgFail = true;
                    wgFailMsg = "createComputePipeline: workgroup_size Z exceeds maxComputeWorkgroupSizeZ";
                }
                else if ((uint64_t)wgInfo.sizeX * wgInfo.sizeY * wgInfo.sizeZ > lim.maxComputeInvocationsPerWorkgroup)
                {
                    wgFail = true;
                    wgFailMsg = "createComputePipeline: workgroup invocation count exceeds maxComputeInvocationsPerWorkgroup";
                }
                else if (wgInfo.workgroupStorageBytes > lim.maxComputeWorkgroupStorageSize)
                {
                    wgFail = true;
                    wgFailMsg = "createComputePipeline: workgroup storage exceeds maxComputeWorkgroupStorageSize";
                }
                else if (requiredSubgroupSize > 0 && (wgInfo.sizeX % requiredSubgroupSize) != 0)
                {
                    wgFail = true;
                    wgFailMsg = "createComputePipeline: workgroup_size X must be a multiple of @subgroup_size";
                }
                if (wgFail)
                {
                    if (autoLayout)
                        wgpuPipelineLayoutRelease(pipeLayout);
                    device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(wgFailMsg));
                    return MakeInvalidComputePipeline(device, labelStr);
                }

                pipelineWorkgroupInvocations =
                    (uint64_t)wgInfo.sizeX * (uint64_t)wgInfo.sizeY * (uint64_t)wgInfo.sizeZ;
                if (requiredSubgroupSize > 0 && device->adapterMaxComputeWorkgroupSubgroups > 0)
                {
                    const uint64_t maxSubgroupInvocations =
                        static_cast<uint64_t>(requiredSubgroupSize) *
                        static_cast<uint64_t>(device->adapterMaxComputeWorkgroupSubgroups);
                    if (pipelineWorkgroupInvocations > maxSubgroupInvocations)
                    {
                        if (autoLayout)
                            wgpuPipelineLayoutRelease(pipeLayout);
                        device->reportError(
                            WGPUErrorType_Internal,
                            pwgpu::ToStringView(
                                "createComputePipeline: workgroup invocation count exceeds "
                                "requiredSubgroupSize * maxComputeWorkgroupSubgroups"));
                        return MakeInvalidComputePipeline(device, labelStr, true);
                    }
                }
                if (pipelineWorkgroupInvocations == 0)
                    pipelineWorkgroupInvocations = 1;
            }
        }

        pwgpu::ComputePipelineBackendDesc backendDesc{};
        backendDesc.device = device;
        backendDesc.layout = pipeLayout;
        backendDesc.spirv = computeSpirv;
        backendDesc.entryPoint = entryPointName.c_str();
        backendDesc.requiredSubgroupSize = requiredSubgroupSize;
        pwgpu::PipelineCreationResult backendPipeline =
            pwgpu::CreateWebGPUComputePipelineBackend(backendDesc);
        if (!backendPipeline.Succeeded())
        {
            device->reportError(backendPipeline.errorType,
                                pwgpu::ToStringView(backendPipeline.message));
            if (autoLayout)
                wgpuPipelineLayoutRelease(pipeLayout);
            return MakeInvalidComputePipeline(
                device, labelStr, backendPipeline.errorType == WGPUErrorType_Internal);
        }

        auto *cp = new WGPUComputePipelineImpl();
        cp->device = device;
        if (labelStr)
            cp->label = labelStr;
        cp->backendPipeline = backendPipeline.backendPipeline;
        cp->layout = pipeLayout;
        cp->entryPoint = entryPointName;
        cp->immediateSlots = immediates.slots;
        cp->workgroupInvocations = pipelineWorkgroupInvocations;
        if (shaderModule && shaderModule->reflection.present)
        {
            for (const auto &ep : shaderModule->reflection.entryPoints)
            {
                if (ep.name == entryPointName && ep.stage == "compute")
                {
                    cp->usesWorkgroupIndex = ep.usesWorkgroupIndex;
                    cp->usesGlobalInvocationIndex = ep.usesGlobalInvocationIndex;
                    break;
                }
            }
        }
        cp->shaderMinBufferSizes = std::move(shaderMinBufferSizes);
        pwgpu::RetainDevice(device);
        // Auto-built layout already has refCount=1 owned by cp; only AddRef for user-supplied layout.
        if (!autoLayout)
            wgpuPipelineLayoutAddRef(pipeLayout);

        return cp;
    }

    WGPUFuture wgpuDeviceCreateComputePipelineAsync(WGPUDevice device,
                                                    WGPUComputePipelineDescriptor const *descriptor,
                                                    WGPUCreateComputePipelineAsyncCallbackInfo callbackInfo)
    {
        if (device)
            device->suppressReportError = true;
        WGPUComputePipeline cp = wgpuDeviceCreateComputePipeline(device, descriptor);
        if (device)
            device->suppressReportError = false;
        if (!cp && device && device->destroyed)
            cp = MakeInvalidComputePipeline(device, descriptor && descriptor->label.data ? descriptor->label.data : nullptr);
        WGPUInstanceImpl *inst = device ? device->instance : nullptr;
        if (!inst || !callbackInfo.callback)
            return inst ? inst->futures.NextId() : WGPUFuture{0};
        auto cb = callbackInfo.callback;
        auto u1 = callbackInfo.userdata1;
        auto u2 = callbackInfo.userdata2;
        return inst->futures.TrackEvent(
            callbackInfo.mode,
            [cb, u1, u2, cp, device]()
            {
                const bool valid = cp && !cp->invalid;
                const bool lost = device && device->destroyed;
                WGPUCreatePipelineAsyncStatus status = WGPUCreatePipelineAsyncStatus_ValidationError;
                if (valid || lost)
                    status = WGPUCreatePipelineAsyncStatus_Success;
                else if (cp && cp->internalError)
                    status = WGPUCreatePipelineAsyncStatus_InternalError;
                cb(status, cp, {nullptr, 0}, u1, u2);
            });
    }

    // ======================================================================
    // ======================================================================

    WGPURenderPipeline wgpuDeviceCreateRenderPipeline(WGPUDevice device, WGPURenderPipelineDescriptor const *descriptor)
    {
        if (!DeviceCanCreate(device, descriptor, "wgpuDeviceCreateRenderPipeline", true))
            return nullptr;

        const char *labelStr = descriptor->label.data ? descriptor->label.data : nullptr;
        const auto &limits = device->limits;

        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->nextInChain, {},
                "wgpuDeviceCreateRenderPipeline",
                "WGPURenderPipelineDescriptor"))
            return MakeInvalidRenderPipeline(device, labelStr);
        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->vertex.nextInChain, {},
                "wgpuDeviceCreateRenderPipeline", "WGPUVertexState"))
            return MakeInvalidRenderPipeline(device, labelStr);
        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->primitive.nextInChain, {},
                "wgpuDeviceCreateRenderPipeline", "WGPUPrimitiveState"))
            return MakeInvalidRenderPipeline(device, labelStr);
        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->multisample.nextInChain, {},
                "wgpuDeviceCreateRenderPipeline", "WGPUMultisampleState"))
            return MakeInvalidRenderPipeline(device, labelStr);
        if (descriptor->depthStencil &&
            !pwgpu::ValidateChainedStruct(
                device, descriptor->depthStencil->nextInChain, {},
                "wgpuDeviceCreateRenderPipeline", "WGPUDepthStencilState"))
            return MakeInvalidRenderPipeline(device, labelStr);
        if (descriptor->fragment &&
            !pwgpu::ValidateChainedStruct(
                device, descriptor->fragment->nextInChain, {},
                "wgpuDeviceCreateRenderPipeline", "WGPUFragmentState"))
            return MakeInvalidRenderPipeline(device, labelStr);

        auto *pipeLayout = reinterpret_cast<WGPUPipelineLayoutImpl *>(descriptor->layout);
        const bool autoLayout = (pipeLayout == nullptr);
        if (!autoLayout)
        {
            if (pipeLayout->invalid)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: layout is invalid"));
                return MakeInvalidRenderPipeline(device, labelStr);
            }
            if (pipeLayout->device != device)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: layout device mismatch"));
                return MakeInvalidRenderPipeline(device, labelStr);
            }
        }

        auto *vertModule = descriptor->vertex.module;
        if (!vertModule || vertModule->invalid ||
            (vertModule->spirv.empty() && vertModule->wgslSource.empty()))
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: vertex.module is null/invalid/empty"));
            return MakeInvalidRenderPipeline(device, labelStr);
        }
        if (vertModule->device != device)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: vertex.module device mismatch"));
            return MakeInvalidRenderPipeline(device, labelStr);
        }

        // SPIR-V ExecutionModel: Vertex = 0, Fragment = 4.
        constexpr uint32_t kExecVertex = 0;
        constexpr uint32_t kExecFragment = 4;

        auto resolveEntry = [&](WGPUShaderModuleImpl *mod, WGPUStringView ep,
                                uint32_t execModel, const char *stageTag,
                                std::string &outName) -> bool
        {
            const bool provided = ep.data != nullptr;
            if (provided)
            {
                outName = pwgpu::ToString(ep);
                for (auto &e : mod->entryPoints)
                    if (e.executionModel == execModel && e.name == outName)
                        return true;
                std::string msg = "createRenderPipeline: ";
                msg += stageTag;
                msg += ".entryPoint does not name a matching entry point in the shader module";
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
                return false;
            }
            int count = 0;
            for (auto &e : mod->entryPoints)
            {
                if (e.executionModel == execModel)
                {
                    ++count;
                    outName = e.name;
                }
            }
            if (count == 0)
            {
                std::string msg = "createRenderPipeline: shader module has no ";
                msg += stageTag;
                msg += " entry point";
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
                return false;
            }
            if (count > 1)
            {
                std::string msg = "createRenderPipeline: ";
                msg += stageTag;
                msg += ".entryPoint omitted but shader module has multiple matching entry points";
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
                return false;
            }
            return true;
        };

        std::string vertEntry;
        if (!resolveEntry(vertModule, descriptor->vertex.entryPoint, kExecVertex, "vertex", vertEntry))
            return MakeInvalidRenderPipeline(device, labelStr);

        {
            std::string constErr = ValidateStageConstants(
                vertModule, "vertex", vertEntry,
                descriptor->vertex.constantCount, descriptor->vertex.constants);
            if (!constErr.empty())
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: " + constErr));
                return MakeInvalidRenderPipeline(device, labelStr);
            }
        }

        std::vector<uint32_t> vertBakedSpirv;
        const std::vector<uint32_t> *vertSpirv = &vertModule->spirv;
        if (!BakeStageSpirvWithConstants(device, "createRenderPipeline", "vertex",
                                         vertModule, vertEntry,
                                         descriptor->vertex.constantCount,
                                         descriptor->vertex.constants,
                                         vertBakedSpirv))
            return MakeInvalidRenderPipeline(device, labelStr);
        if (!vertBakedSpirv.empty())
            vertSpirv = &vertBakedSpirv;

        auto primTopology = descriptor->primitive.topology;
        if (primTopology == WGPUPrimitiveTopology(0))
            primTopology = WGPUPrimitiveTopology_TriangleList;
        auto cullMode = descriptor->primitive.cullMode;
        if (cullMode == WGPUCullMode(0))
            cullMode = WGPUCullMode_None;
        if (!ValidatePrimitiveState(device, descriptor->primitive))
            return MakeInvalidRenderPipeline(device, labelStr);

        auto msCount = descriptor->multisample.count;
        if (msCount == 0)
            msCount = 1;
        if (!ValidateMultisampleState(device, descriptor->multisample))
            return MakeInvalidRenderPipeline(device, labelStr);

        bool hasDepthStencil = (descriptor->depthStencil != nullptr);
        if (hasDepthStencil)
        {
            if (!ValidateDepthStencilState(device, *descriptor->depthStencil, primTopology))
                return MakeInvalidRenderPipeline(device, labelStr);
        }

        if (descriptor->vertex.bufferCount > limits.maxVertexBuffers)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: vertex.bufferCount exceeds maxVertexBuffers"));
            return MakeInvalidRenderPipeline(device, labelStr);
        }

        if (descriptor->vertex.bufferCount > 0 && !descriptor->vertex.buffers)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: vertex.bufferCount > 0 but buffers is null"));
            return MakeInvalidRenderPipeline(device, labelStr);
        }

        uint32_t totalAttributes = 0;
        std::set<uint32_t> usedShaderLocations;
        std::map<uint32_t, WGPUVertexFormat> locationToFormat;
        for (size_t i = 0; i < descriptor->vertex.bufferCount; ++i)
        {
            const auto &vbuf = descriptor->vertex.buffers[i];
            if (pwgpu::IsNullVertexBufferLayout(vbuf))
                continue; // null slot
            if (!ValidateVertexBufferLayout(device, vbuf, usedShaderLocations))
                return MakeInvalidRenderPipeline(device, labelStr);
            totalAttributes += static_cast<uint32_t>(vbuf.attributeCount);
            for (size_t a = 0; a < vbuf.attributeCount; ++a)
                locationToFormat[vbuf.attributes[a].shaderLocation] = vbuf.attributes[a].format;
        }
        if (totalAttributes > limits.maxVertexAttributes)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: total vertex attributes exceeds maxVertexAttributes"));
            return MakeInvalidRenderPipeline(device, labelStr);
        }

        // Validate vertex shader inputs against vertex attribute state.
        {
            auto vertexFormatBaseType = [](WGPUVertexFormat f) -> pwgpu::ShaderOutputBaseType
            {
                switch (f)
                {
                case WGPUVertexFormat_Uint8:
                case WGPUVertexFormat_Uint8x2:
                case WGPUVertexFormat_Uint8x4:
                case WGPUVertexFormat_Uint16:
                case WGPUVertexFormat_Uint16x2:
                case WGPUVertexFormat_Uint16x4:
                case WGPUVertexFormat_Uint32:
                case WGPUVertexFormat_Uint32x2:
                case WGPUVertexFormat_Uint32x3:
                case WGPUVertexFormat_Uint32x4:
                    return pwgpu::ShaderOutputBaseType::Uint;
                case WGPUVertexFormat_Sint8:
                case WGPUVertexFormat_Sint8x2:
                case WGPUVertexFormat_Sint8x4:
                case WGPUVertexFormat_Sint16:
                case WGPUVertexFormat_Sint16x2:
                case WGPUVertexFormat_Sint16x4:
                case WGPUVertexFormat_Sint32:
                case WGPUVertexFormat_Sint32x2:
                case WGPUVertexFormat_Sint32x3:
                case WGPUVertexFormat_Sint32x4:
                    return pwgpu::ShaderOutputBaseType::Sint;
                default:
                    return pwgpu::ShaderOutputBaseType::Float;
                }
            };
            std::map<uint32_t, pwgpu::VertexInputInfo> vertInputs;
            std::string reflErr;
            if (pwgpu::GetVertexInputTypes(*vertSpirv, vertEntry, vertInputs, reflErr))
            {
                for (const auto &[loc, info] : vertInputs)
                {
                    auto it = locationToFormat.find(loc);
                    if (it == locationToFormat.end())
                    {
                        device->reportError(
                            WGPUErrorType_Validation,
                            pwgpu::ToStringView("createRenderPipeline: vertex shader input location has no "
                                                "matching vertex attribute in vertex state"));
                        return MakeInvalidRenderPipeline(device, labelStr);
                    }
                    auto fmtType = vertexFormatBaseType(it->second);
                    if (info.baseType != pwgpu::ShaderOutputBaseType::Unknown && fmtType != info.baseType)
                    {
                        device->reportError(
                            WGPUErrorType_Validation,
                            pwgpu::ToStringView("createRenderPipeline: vertex attribute format type is "
                                                "incompatible with shader input type"));
                        return MakeInvalidRenderPipeline(device, labelStr);
                    }
                }
            }
        }

        bool hasFragment = (descriptor->fragment != nullptr);
        WGPUShaderModuleImpl *fragModuleSrc = nullptr;
        std::vector<uint32_t> fragBakedSpirv;
        const std::vector<uint32_t> *fragSpirv = nullptr;
        std::string fragEntry;
        pwgpu::FragmentOutputBuiltins fragBuiltins{};
        if (hasFragment)
        {
            fragModuleSrc = descriptor->fragment->module;
            if (!fragModuleSrc || fragModuleSrc->invalid ||
                (fragModuleSrc->spirv.empty() && fragModuleSrc->wgslSource.empty()))
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: fragment.module is null/invalid/empty"));
                return MakeInvalidRenderPipeline(device, labelStr);
            }
            if (fragModuleSrc->device != device)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: fragment.module device mismatch"));
                return MakeInvalidRenderPipeline(device, labelStr);
            }
            if (!resolveEntry(fragModuleSrc, descriptor->fragment->entryPoint, kExecFragment, "fragment", fragEntry))
                return MakeInvalidRenderPipeline(device, labelStr);

            {
                std::string constErr = ValidateStageConstants(
                    fragModuleSrc, "fragment", fragEntry,
                    descriptor->fragment->constantCount, descriptor->fragment->constants);
                if (!constErr.empty())
                {
                    device->reportError(WGPUErrorType_Validation,
                                        pwgpu::ToStringView("createRenderPipeline: " + constErr));
                    return MakeInvalidRenderPipeline(device, labelStr);
                }
            }

            fragSpirv = &fragModuleSrc->spirv;
            if (!BakeStageSpirvWithConstants(device, "createRenderPipeline", "fragment",
                                             fragModuleSrc, fragEntry,
                                             descriptor->fragment->constantCount,
                                             descriptor->fragment->constants,
                                             fragBakedSpirv))
                return MakeInvalidRenderPipeline(device, labelStr);
            if (!fragBakedSpirv.empty())
                fragSpirv = &fragBakedSpirv;

            {
                std::string bErr;
                pwgpu::GetFragmentOutputBuiltins(*fragSpirv, fragEntry, fragBuiltins, bErr);
            }
            if (fragBuiltins.hasFragDepth)
            {
                const bool hasDepthAspect =
                    hasDepthStencil && pwgpu::HasDepthAspect(descriptor->depthStencil->format);
                if (!hasDepthAspect)
                {
                    device->reportError(WGPUErrorType_Validation,
                                        pwgpu::ToStringView("createRenderPipeline: fragment shader writes @builtin(frag_depth) but depthStencil format lacks a depth aspect"));
                    return MakeInvalidRenderPipeline(device, labelStr);
                }
            }
            if (fragBuiltins.hasSampleMask && descriptor->multisample.alphaToCoverageEnabled)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: fragment shader writes @builtin(sample_mask) with alphaToCoverageEnabled"));
                return MakeInvalidRenderPipeline(device, labelStr);
            }
        }

        PipelineImmediates immediates;
        immediates.Add(vertModule, vertEntry);
        if (hasFragment)
            immediates.Add(fragModuleSrc, fragEntry);

        if (const std::string immediateErr = immediates.Validate(device, pipeLayout); !immediateErr.empty())
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: " + immediateErr));
            return MakeInvalidRenderPipeline(device, labelStr);
        }

        std::vector<pwgpu::ShaderMinBufferBinding> shaderMinBufferSizes;
        if (autoLayout)
        {
            std::vector<pwgpu::AutoLayoutStageInput> stageInputs;
            stageInputs.emplace_back();
            stageInputs.back().spirv = vertSpirv;
            stageInputs.back().entryPoint = vertEntry;
            stageInputs.back().executionModel = kExecVertex;
            stageInputs.back().visibility = WGPUShaderStage_Vertex;
            if (hasFragment)
            {
                stageInputs.emplace_back();
                stageInputs.back().spirv = fragSpirv;
                stageInputs.back().entryPoint = fragEntry;
                stageInputs.back().executionModel = kExecFragment;
                stageInputs.back().visibility = WGPUShaderStage_Fragment;
            }
            std::set<pwgpu::BindingKey> vsUsedAuto, fsUsedAuto;
            std::set<std::string> vsUsedNamesAuto, fsUsedNamesAuto;
            std::set<pwgpu::BindingResourceKey> vsUsedResourcesAuto, fsUsedResourcesAuto;
            pwgpu::BindingTextureFormatMap vsStorageFormatsAuto, fsStorageFormatsAuto;
            AttachReflectionToStage(stageInputs[0], vertModule, vsUsedAuto, vsUsedNamesAuto,
                                    vsUsedResourcesAuto, vsStorageFormatsAuto, vertEntry);
            if (hasFragment)
                AttachReflectionToStage(stageInputs[1], fragModuleSrc, fsUsedAuto,
                                        fsUsedNamesAuto, fsUsedResourcesAuto,
                                        fsStorageFormatsAuto, fragEntry);
            std::string errMsg;
            pipeLayout = pwgpu::BuildAutoPipelineLayout(
                device, stageInputs, immediates.LayoutSize(), errMsg, &shaderMinBufferSizes);
            if (!pipeLayout)
            {
                std::string full = "createRenderPipeline: " + errMsg;
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(full));
                return MakeInvalidRenderPipeline(device, labelStr);
            }
        }
        else
        {
            // Validate layout-shader binding compatibility (visibility, type, presence).
            std::vector<pwgpu::LayoutCompatStageInput> compatStages;
            compatStages.push_back({vertSpirv, vertEntry, kExecVertex, WGPUShaderStage_Vertex});
            if (hasFragment)
                compatStages.push_back(
                    {fragSpirv, fragEntry, kExecFragment, WGPUShaderStage_Fragment});
            std::set<pwgpu::BindingKey> vsUsed, vsCmp, fsUsed, fsCmp;
            std::set<std::string> vsUsedNames, fsUsedNames;
            std::set<pwgpu::BindingResourceKey> vsUsedResources, fsUsedResources;
            pwgpu::BindingTextureFormatMap vsStorageFormats, fsStorageFormats;
            AttachReflectionToStage(compatStages[0], vertModule, vsUsed, vsUsedNames,
                                    vsUsedResources, vsStorageFormats, vsCmp, vertEntry);
            if (hasFragment)
                AttachReflectionToStage(compatStages[1], fragModuleSrc, fsUsed, fsUsedNames,
                                        fsUsedResources, fsStorageFormats, fsCmp, fragEntry);
            std::string compatErr =
                pwgpu::ValidateExplicitLayoutCompat(pipeLayout, compatStages, &shaderMinBufferSizes);
            if (!compatErr.empty())
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: " + compatErr));
                return MakeInvalidRenderPipeline(device, labelStr);
            }
            std::string pairErr = pwgpu::ValidateTextureSamplerPairs(*vertSpirv, pipeLayout);
            if (pairErr.empty() && hasFragment && fragSpirv != vertSpirv)
                pairErr = pwgpu::ValidateTextureSamplerPairs(*fragSpirv, pipeLayout);
            if (!pairErr.empty())
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: " + pairErr));
                return MakeInvalidRenderPipeline(device, labelStr);
            }
        }

        // Validate inter-stage interface (§10.3.1): vertex output checks run even
        // when no fragment stage is present; fragment checks run when hasFragment.
        {
            std::map<uint32_t, pwgpu::VaryingInfo> vertVaryingOuts;
            std::string vertReflErr;
            const bool gotVert = pwgpu::GetVaryingInfos(
                *vertSpirv, vertEntry, kExecVertex, false, vertVaryingOuts, vertReflErr);
            if (gotVert)
            {
                const uint32_t deviceMaxInterStage = device->limits.maxInterStageShaderVariables;

                uint32_t clipSlots = 0;
                {
                    std::string cdErr;
                    const uint32_t n =
                        pwgpu::CountVertexClipDistancesArraySize(*vertSpirv, vertEntry, cdErr);
                    if (n > 0)
                        clipSlots = (n + 3u) / 4u;
                }

                // Spec §10.3.1: clip_distances decrements both maxVertexShaderOutputVariables
                // and maxVertexShaderOutputLocation by ceil(N / 4), but does NOT reduce
                // maxFragmentShaderInputVariables.
                const uint32_t maxVertLocLimit =
                    (clipSlots < deviceMaxInterStage) ? (deviceMaxInterStage - clipSlots) : 0u;
                for (const auto &[loc, _] : vertVaryingOuts)
                {
                    if (loc >= maxVertLocLimit)
                    {
                        if (autoLayout)
                            wgpuPipelineLayoutRelease(pipeLayout);
                        device->reportError(
                            WGPUErrorType_Validation,
                            pwgpu::ToStringView(
                                "createRenderPipeline: vertex shader output location exceeds "
                                "maxInterStageShaderVariables - 1"));
                        return MakeInvalidRenderPipeline(device, labelStr);
                    }
                }

                uint32_t maxVertOut = maxVertLocLimit;
                if (primTopology == WGPUPrimitiveTopology_PointList && maxVertOut > 0)
                    maxVertOut -= 1;
                if (vertVaryingOuts.size() > maxVertOut)
                {
                    if (autoLayout)
                        wgpuPipelineLayoutRelease(pipeLayout);
                    device->reportError(
                        WGPUErrorType_Validation,
                        pwgpu::ToStringView(
                            "createRenderPipeline: vertex shader user-defined output count "
                            "exceeds maxInterStageShaderVariables"));
                    return MakeInvalidRenderPipeline(device, labelStr);
                }

                if (hasFragment)
                {
                    std::map<uint32_t, pwgpu::VaryingInfo> fragVaryingIns;
                    std::string fragReflErr;
                    const bool gotFrag = pwgpu::GetVaryingInfos(
                        *fragSpirv, fragEntry, kExecFragment, true, fragVaryingIns, fragReflErr);
                    if (gotFrag)
                    {
                        for (const auto &[loc, fragInfo] : fragVaryingIns)
                        {
                            auto it = vertVaryingOuts.find(loc);
                            if (it == vertVaryingOuts.end())
                            {
                                if (autoLayout)
                                    wgpuPipelineLayoutRelease(pipeLayout);
                                device->reportError(
                                    WGPUErrorType_Validation,
                                    pwgpu::ToStringView(
                                        "createRenderPipeline: fragment shader input location has no "
                                        "matching vertex shader output at the same location"));
                                return MakeInvalidRenderPipeline(device, labelStr);
                            }

                            const auto &vertInfo = it->second;
                            if (fragInfo.baseType != pwgpu::ShaderOutputBaseType::Unknown &&
                                vertInfo.baseType != pwgpu::ShaderOutputBaseType::Unknown &&
                                fragInfo.baseType != vertInfo.baseType)
                            {
                                if (autoLayout)
                                    wgpuPipelineLayoutRelease(pipeLayout);
                                device->reportError(
                                    WGPUErrorType_Validation,
                                    pwgpu::ToStringView(
                                        "createRenderPipeline: fragment shader input type does not "
                                        "match vertex shader output type at the same location"));
                                return MakeInvalidRenderPipeline(device, labelStr);
                            }

                            if (fragInfo.vecSize != vertInfo.vecSize &&
                                fragInfo.vecSize != 0 &&
                                vertInfo.vecSize != 0)
                            {
                                if (autoLayout)
                                    wgpuPipelineLayoutRelease(pipeLayout);
                                device->reportError(
                                    WGPUErrorType_Validation,
                                    pwgpu::ToStringView(
                                        "createRenderPipeline: fragment shader input component count "
                                        "does not match vertex shader output at the same location"));
                                return MakeInvalidRenderPipeline(device, labelStr);
                            }

                            if (fragInfo.isFlat != vertInfo.isFlat ||
                                fragInfo.isNoPerspective != vertInfo.isNoPerspective ||
                                fragInfo.isCentroid != vertInfo.isCentroid ||
                                fragInfo.isSample != vertInfo.isSample)
                            {
                                if (autoLayout)
                                    wgpuPipelineLayoutRelease(pipeLayout);
                                device->reportError(
                                    WGPUErrorType_Validation,
                                    pwgpu::ToStringView(
                                        "createRenderPipeline: interpolation attributes of fragment "
                                        "shader input do not match vertex shader output at the same "
                                        "location"));
                                return MakeInvalidRenderPipeline(device, labelStr);
                            }

                            if (loc >= deviceMaxInterStage)
                            {
                                if (autoLayout)
                                    wgpuPipelineLayoutRelease(pipeLayout);
                                device->reportError(
                                    WGPUErrorType_Validation,
                                    pwgpu::ToStringView(
                                        "createRenderPipeline: fragment shader input location exceeds "
                                        "maxInterStageShaderVariables - 1"));
                                return MakeInvalidRenderPipeline(device, labelStr);
                            }
                        }

                        uint32_t interStageBuiltinCount = 0;
                        {
                            std::string bErr;
                            pwgpu::CountFragmentInterStageBuiltins(
                                *fragSpirv, fragEntry, interStageBuiltinCount, bErr);
                        }
                        const uint32_t maxFragIn =
                            (interStageBuiltinCount < deviceMaxInterStage)
                                ? (deviceMaxInterStage - interStageBuiltinCount)
                                : 0u;
                        if (fragVaryingIns.size() > maxFragIn)
                        {
                            if (autoLayout)
                                wgpuPipelineLayoutRelease(pipeLayout);
                            device->reportError(
                                WGPUErrorType_Validation,
                                pwgpu::ToStringView(
                                    "createRenderPipeline: fragment shader user-defined input count "
                                    "exceeds maxInterStageShaderVariables"));
                            return MakeInvalidRenderPipeline(device, labelStr);
                        }
                    }
                }
            }
        }

        uint32_t colorAttachmentBytesPerSample = 0;
        bool usesDualSourceBlending = false;

        if (hasFragment)
        {
            if (descriptor->fragment->targetCount > limits.maxColorAttachments)
            {
                if (autoLayout)
                    wgpuPipelineLayoutRelease(pipeLayout);
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: fragment.targetCount exceeds maxColorAttachments"));
                return MakeInvalidRenderPipeline(device, labelStr);
            }

            if (descriptor->fragment->targetCount > 0 && !descriptor->fragment->targets)
            {
                if (autoLayout)
                    wgpuPipelineLayoutRelease(pipeLayout);
                device->reportError(
                    WGPUErrorType_Validation,
                    pwgpu::ToStringView("createRenderPipeline: fragment.targetCount > 0 but targets is null"));
                return MakeInvalidRenderPipeline(device, labelStr);
            }

            std::vector<pwgpu::FragmentOutputInfo> fragOutInfos;
            {
                std::string reflErr;
                pwgpu::GetFragmentOutputTypes(*fragSpirv, fragEntry, fragOutInfos, reflErr);
            }

            for (const auto &outInfo : fragOutInfos)
            {
                if (outInfo.location >= limits.maxColorAttachments)
                {
                    if (autoLayout)
                        wgpuPipelineLayoutRelease(pipeLayout);
                    device->reportError(
                        WGPUErrorType_Validation,
                        pwgpu::ToStringView(
                            "createRenderPipeline: fragment shader output location >= maxColorAttachments"));
                    return MakeInvalidRenderPipeline(device, labelStr);
                }
            }

            // §10.3.6: dual-source blend factors require the fragment shader to
            // declare a @blend_src(1) output. Compute once for use across all targets.
            bool fragHasBlendSrc1 = false;
            {
                std::string reflErr;
                fragHasBlendSrc1 = pwgpu::HasBlendSrc1Output(*fragSpirv, fragEntry, reflErr);
            }

            for (size_t i = 0; i < descriptor->fragment->targetCount; ++i)
            {
                const auto &ct = descriptor->fragment->targets[i];

                if (ct.format == WGPUTextureFormat_Undefined)
                {
                    continue;
                }

                if (pwgpu::IsDepthStencilFormat(ct.format))
                {
                    device->reportError(WGPUErrorType_Validation,
                                        pwgpu::ToStringView("createRenderPipeline: color target format must be a color format, not depth/stencil"));
                    return MakeInvalidRenderPipeline(device, labelStr);
                }

                {
                    const bool tier1Rp =
                        DeviceHasFeature(device, WGPUFeatureName_TextureFormatsTier1);
                    if (!pwgpu::IsRenderableFormat(ct.format) &&
                        !(tier1Rp && pwgpu::IsRenderableFormatTier1(ct.format)))
                    {
                        device->reportError(
                            WGPUErrorType_Validation,
                            pwgpu::ToStringView(
                                "createRenderPipeline: color target format is not renderable"));
                        return MakeInvalidRenderPipeline(device, labelStr);
                    }
                    if (ct.format == WGPUTextureFormat_RG11B10Ufloat &&
                        !DeviceHasFeature(device, WGPUFeatureName_RG11B10UfloatRenderable))
                    {
                        device->reportError(
                            WGPUErrorType_Validation,
                            pwgpu::ToStringView(
                                "createRenderPipeline: RG11B10Ufloat color target requires "
                                "RG11B10UfloatRenderable feature"));
                        return MakeInvalidRenderPipeline(device, labelStr);
                    }
                }

                {
                    auto fmtType = pwgpu::GetColorFormatSampleType(ct.format);
                    uint32_t fmtChannels = pwgpu::GetColorFormatChannelCount(ct.format);
                    bool hasBlendSrc0 = false;
                    for (const auto &outInfo : fragOutInfos)
                    {
                        if (outInfo.location != static_cast<uint32_t>(i))
                            continue;

                        if (outInfo.blendSrc == 0)
                            hasBlendSrc0 = true;

                        if (fmtType != pwgpu::ColorSampleType::Unknown &&
                            outInfo.baseType != pwgpu::ShaderOutputBaseType::Unknown)
                        {
                            bool match = false;
                            switch (fmtType)
                            {
                            case pwgpu::ColorSampleType::Float:
                                match = (outInfo.baseType == pwgpu::ShaderOutputBaseType::Float);
                                break;
                            case pwgpu::ColorSampleType::Uint:
                                match = (outInfo.baseType == pwgpu::ShaderOutputBaseType::Uint);
                                break;
                            case pwgpu::ColorSampleType::Sint:
                                match = (outInfo.baseType == pwgpu::ShaderOutputBaseType::Sint);
                                break;
                            default:
                                match = true;
                                break;
                            }
                            if (!match)
                            {
                                if (autoLayout)
                                    wgpuPipelineLayoutRelease(pipeLayout);
                                device->reportError(
                                    WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: fragment shader output type "
                                                        "is incompatible with color target format"));
                                return MakeInvalidRenderPipeline(device, labelStr);
                            }
                        }

                        if (fmtChannels > 0 && outInfo.vecSize < fmtChannels)
                        {
                            if (autoLayout)
                                wgpuPipelineLayoutRelease(pipeLayout);
                            device->reportError(
                                WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: fragment shader output has fewer "
                                                    "components than color target format requires"));
                            return MakeInvalidRenderPipeline(device, labelStr);
                        }
                    }

                    if (ct.writeMask != 0 && !hasBlendSrc0)
                    {
                        if (autoLayout)
                            wgpuPipelineLayoutRelease(pipeLayout);
                        device->reportError(
                            WGPUErrorType_Validation,
                            pwgpu::ToStringView("createRenderPipeline: color target has non-zero writeMask "
                                                "but fragment shader has no @blend_src(0) output at this location"));
                        return MakeInvalidRenderPipeline(device, labelStr);
                    }
                }

                if (ct.writeMask > 0xF)
                {
                    device->reportError(WGPUErrorType_Validation,
                                        pwgpu::ToStringView("createRenderPipeline: color target writeMask > 0xF"));
                    return MakeInvalidRenderPipeline(device, labelStr);
                }

                if (ct.blend)
                {
                    const bool f32Blendable =
                        DeviceHasFeature(device, WGPUFeatureName_Float32Blendable);
                    const bool tier1Blend =
                        DeviceHasFeature(device, WGPUFeatureName_TextureFormatsTier1);
                    if (!pwgpu::IsBlendableFormat(ct.format, f32Blendable, tier1Blend))
                    {
                        device->reportError(WGPUErrorType_Validation,
                                            pwgpu::ToStringView("createRenderPipeline: blend set but format not blendable"));
                        return MakeInvalidRenderPipeline(device, labelStr);
                    }

                    if (!ValidateBlendComponent(device, ct.blend->color) ||
                        !ValidateBlendComponent(device, ct.blend->alpha))
                        return MakeInvalidRenderPipeline(device, labelStr);

                    // §10.3.4 Fragment State (spec.txt:19978-19990): if
                    // color.srcFactor or color.dstFactor uses the source alpha
                    // ("src-alpha", "one-minus-src-alpha", "src-alpha-saturated",
                    // "src1-alpha", or "one-minus-src1-alpha"), the fragment
                    // output at this @location must have an alpha channel
                    // (i.e., be a vec4).
                    auto readsSrcAlpha = [](WGPUBlendFactor f)
                    {
                        return f == WGPUBlendFactor_SrcAlpha ||
                               f == WGPUBlendFactor_OneMinusSrcAlpha ||
                               f == WGPUBlendFactor_SrcAlphaSaturated ||
                               f == WGPUBlendFactor_Src1Alpha ||
                               f == WGPUBlendFactor_OneMinusSrc1Alpha;
                    };
                    auto colorSrcF = ct.blend->color.srcFactor == WGPUBlendFactor(0)
                                         ? WGPUBlendFactor_One
                                         : ct.blend->color.srcFactor;
                    auto colorDstF = ct.blend->color.dstFactor == WGPUBlendFactor(0)
                                         ? WGPUBlendFactor_Zero
                                         : ct.blend->color.dstFactor;
                    if (readsSrcAlpha(colorSrcF) || readsSrcAlpha(colorDstF))
                    {
                        for (const auto &outInfo : fragOutInfos)
                        {
                            if (outInfo.location == static_cast<uint32_t>(i) && outInfo.vecSize < 4)
                            {
                                if (autoLayout)
                                    wgpuPipelineLayoutRelease(pipeLayout);
                                device->reportError(
                                    WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: color blend factor reads "
                                                        "src-alpha but fragment output is not vec4"));
                                return MakeInvalidRenderPipeline(device, labelStr);
                            }
                        }
                    }

                    auto colorOp = ct.blend->color.operation;
                    if (colorOp == WGPUBlendOperation(0))
                        colorOp = WGPUBlendOperation_Add;
                    auto colorSrc = ct.blend->color.srcFactor;
                    if (colorSrc == WGPUBlendFactor(0))
                        colorSrc = WGPUBlendFactor_One;
                    auto colorDst = ct.blend->color.dstFactor;
                    if (colorDst == WGPUBlendFactor(0))
                        colorDst = WGPUBlendFactor_Zero;

                    auto alphaOp = ct.blend->alpha.operation;
                    if (alphaOp == WGPUBlendOperation(0))
                        alphaOp = WGPUBlendOperation_Add;
                    auto alphaSrc = ct.blend->alpha.srcFactor;
                    if (alphaSrc == WGPUBlendFactor(0))
                        alphaSrc = WGPUBlendFactor_One;
                    auto alphaDst = ct.blend->alpha.dstFactor;
                    if (alphaDst == WGPUBlendFactor(0))
                        alphaDst = WGPUBlendFactor_Zero;

                    auto isDualSrc = [](WGPUBlendFactor f)
                    {
                        return f == WGPUBlendFactor_Src1 || f == WGPUBlendFactor_OneMinusSrc1 ||
                               f == WGPUBlendFactor_Src1Alpha || f == WGPUBlendFactor_OneMinusSrc1Alpha;
                    };
                    const bool blendUsesDualSrc =
                        isDualSrc(colorSrc) || isDualSrc(colorDst) ||
                        isDualSrc(alphaSrc) || isDualSrc(alphaDst);
                    if (blendUsesDualSrc)
                    {
                        // §10.3.6: a dual-source blend factor requires the fragment
                        // shader to declare a @blend_src(1) output. Without it, the
                        // pipeline must be invalid even if the dual-source-blending
                        // feature is enabled and the writeMask is 0.
                        if (!fragHasBlendSrc1)
                        {
                            device->reportError(
                                WGPUErrorType_Validation,
                                pwgpu::ToStringView(
                                    "createRenderPipeline: blend factor requires fragment "
                                    "shader @blend_src(1) output"));
                            return MakeInvalidRenderPipeline(device, labelStr);
                        }
                        usesDualSourceBlending = true;
                    }
                }
            }

            if (usesDualSourceBlending)
            {
                if (descriptor->fragment->targetCount > 1)
                {
                    if (autoLayout)
                        wgpuPipelineLayoutRelease(pipeLayout);
                    device->reportError(
                        WGPUErrorType_Validation,
                        pwgpu::ToStringView("createRenderPipeline: dual-source blending requires exactly 1 color target"));
                    return MakeInvalidRenderPipeline(device, labelStr);
                }

                for (const auto &outInfo : fragOutInfos)
                {
                    if (outInfo.location != 0)
                    {
                        if (autoLayout)
                            wgpuPipelineLayoutRelease(pipeLayout);
                        device->reportError(
                            WGPUErrorType_Validation,
                            pwgpu::ToStringView(
                                "createRenderPipeline: dual-source blending forbids fragment outputs at location >= 1"));
                        return MakeInvalidRenderPipeline(device, labelStr);
                    }
                }
            }

            {
                std::vector<WGPUTextureFormat> fmts;
                fmts.reserve(descriptor->fragment->targetCount);
                for (size_t i = 0; i < descriptor->fragment->targetCount; ++i)
                    fmts.push_back(descriptor->fragment->targets[i].format);
                colorAttachmentBytesPerSample = pwgpu::ComputeBytesPerSampleFromFormats(fmts.data(), fmts.size());
            }

            if (colorAttachmentBytesPerSample > limits.maxColorAttachmentBytesPerSample)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("createRenderPipeline: color attachment bytes per sample exceeds limit"));
                return MakeInvalidRenderPipeline(device, labelStr);
            }

            if (descriptor->multisample.alphaToCoverageEnabled)
            {
                if (descriptor->fragment->targetCount == 0 || descriptor->fragment->targets[0].format == WGPUTextureFormat_Undefined)
                {
                    device->reportError(WGPUErrorType_Validation,
                                        pwgpu::ToStringView("createRenderPipeline: alphaToCoverage requires non-null targets[0]"));
                    return MakeInvalidRenderPipeline(device, labelStr);
                }
                if (!pwgpu::IsBlendableFormat(descriptor->fragment->targets[0].format,
                                              DeviceHasFeature(device, WGPUFeatureName_Float32Blendable),
                                              DeviceHasFeature(device, WGPUFeatureName_TextureFormatsTier1)) ||
                    !pwgpu::FormatHasAlphaChannel(descriptor->fragment->targets[0].format))
                {
                    device->reportError(WGPUErrorType_Validation,
                                        pwgpu::ToStringView("createRenderPipeline: alphaToCoverage targets[0] must be blendable with alpha"));
                    return MakeInvalidRenderPipeline(device, labelStr);
                }
            }
        }

        bool hasAnyColorTarget = false;
        if (hasFragment)
        {
            for (size_t i = 0; i < descriptor->fragment->targetCount; ++i)
            {
                if (descriptor->fragment->targets[i].format != WGPUTextureFormat_Undefined)
                {
                    hasAnyColorTarget = true;
                    break;
                }
            }
        }
        if (!hasAnyColorTarget && !hasDepthStencil)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: must have at least one color or depth-stencil attachment"));
            return MakeInvalidRenderPipeline(device, labelStr);
        }

        if (descriptor->multisample.alphaToCoverageEnabled && !hasFragment)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("createRenderPipeline: alphaToCoverage requires fragment stage"));
            return MakeInvalidRenderPipeline(device, labelStr);
        }

        pwgpu::RenderPipelineBackendDesc backendDesc{};
        backendDesc.device = device;
        backendDesc.layout = pipeLayout;
        backendDesc.descriptor = descriptor;
        backendDesc.vertexSpirv = vertSpirv;
        backendDesc.vertexEntryPoint = vertEntry.c_str();
        backendDesc.fragmentSpirv = fragSpirv;
        backendDesc.fragmentEntryPoint = hasFragment ? fragEntry.c_str() : nullptr;
        backendDesc.primitiveTopology = primTopology;
        backendDesc.sampleCount = msCount;
        backendDesc.hasFragment = hasFragment;
        backendDesc.hasDepthStencil = hasDepthStencil;
        backendDesc.fragmentWritesFragDepth = fragBuiltins.hasFragDepth;
        pwgpu::PipelineCreationResult backendPipeline =
            pwgpu::CreateWebGPURenderPipelineBackend(backendDesc);
        if (!backendPipeline.Succeeded())
        {
            device->reportError(backendPipeline.errorType,
                                pwgpu::ToStringView(backendPipeline.message));
            if (autoLayout)
                wgpuPipelineLayoutRelease(pipeLayout);
            return MakeInvalidRenderPipeline(
                device, labelStr, backendPipeline.errorType == WGPUErrorType_Internal);
        }

        auto *rp = new WGPURenderPipelineImpl();
        rp->device = device;
        if (labelStr)
            rp->label = labelStr;
        rp->backendPipeline = backendPipeline.backendPipeline;
        rp->layout = pipeLayout;
        rp->immediateSlots = immediates.slots;
        rp->sampleCount = msCount;
        rp->vertexEntryPoint = vertEntry;
        rp->primitiveTopology = primTopology;
        rp->stripIndexFormat = descriptor->primitive.stripIndexFormat;
        rp->shaderMinBufferSizes = std::move(shaderMinBufferSizes);
        if (hasFragment)
            rp->fragmentEntryPoint = fragEntry;

        rp->vertexBufferLayouts.resize(descriptor->vertex.bufferCount);
        for (size_t s = 0; s < descriptor->vertex.bufferCount; ++s)
        {
            const auto &vbuf = descriptor->vertex.buffers[s];
            auto &info = rp->vertexBufferLayouts[s];
            if (pwgpu::IsNullVertexBufferLayout(vbuf))
            {
                info.used = false;
                continue;
            }
            info.used = true;
            info.arrayStride = vbuf.arrayStride;
            info.stepMode =
                vbuf.stepMode == WGPUVertexStepMode_Undefined ? WGPUVertexStepMode_Vertex : vbuf.stepMode;
            uint64_t lastStride = 0;
            for (size_t a = 0; a < vbuf.attributeCount; ++a)
            {
                const auto &attr = vbuf.attributes[a];
                uint64_t end = static_cast<uint64_t>(attr.offset) + pwgpu::VertexFormatByteSize(attr.format);
                if (end > lastStride)
                    lastStride = end;
            }
            info.lastStride = lastStride;
        }

        if (hasFragment)
        {
            for (size_t i = 0; i < descriptor->fragment->targetCount; ++i)
                rp->colorFormats.push_back(descriptor->fragment->targets[i].format);
        }
        if (hasDepthStencil)
            rp->depthStencilFormat = descriptor->depthStencil->format;

        // Compute writesDepth/writesStencil (§10.3.1)
        if (hasDepthStencil)
        {
            const auto &ds = *descriptor->depthStencil;
            rp->writesDepth = (ds.depthWriteEnabled == WGPUOptionalBool_True);

            if (ds.stencilWriteMask != 0)
            {
                auto primCull = cullMode;

                auto stencilWrites = [](const WGPUStencilFaceState &face)
                {
                    auto p = face.passOp;
                    if (p == WGPUStencilOperation(0))
                        p = WGPUStencilOperation_Keep;
                    auto df = face.depthFailOp;
                    if (df == WGPUStencilOperation(0))
                        df = WGPUStencilOperation_Keep;
                    auto f = face.failOp;
                    if (f == WGPUStencilOperation(0))
                        f = WGPUStencilOperation_Keep;
                    return p != WGPUStencilOperation_Keep || df != WGPUStencilOperation_Keep || f != WGPUStencilOperation_Keep;
                };

                if (primCull != WGPUCullMode_Front && stencilWrites(ds.stencilFront))
                    rp->writesStencil = true;
                if (primCull != WGPUCullMode_Back && stencilWrites(ds.stencilBack))
                    rp->writesStencil = true;
            }
        }

        pwgpu::RetainDevice(device);
        // Auto-built layout already has refCount=1 owned by rp; only AddRef for user-supplied layout.
        if (!autoLayout)
            wgpuPipelineLayoutAddRef(pipeLayout);

        return rp;
    }

    WGPUFuture wgpuDeviceCreateRenderPipelineAsync(WGPUDevice device,
                                                   WGPURenderPipelineDescriptor const *descriptor,
                                                   WGPUCreateRenderPipelineAsyncCallbackInfo callbackInfo)
    {
        if (device)
            device->suppressReportError = true;
        WGPURenderPipeline rp = wgpuDeviceCreateRenderPipeline(device, descriptor);
        if (device)
            device->suppressReportError = false;
        if (!rp && device && device->destroyed)
            rp = MakeInvalidRenderPipeline(device, descriptor && descriptor->label.data ? descriptor->label.data : nullptr);
        WGPUInstanceImpl *inst = device ? device->instance : nullptr;
        if (!inst || !callbackInfo.callback)
            return inst ? inst->futures.NextId() : WGPUFuture{0};
        auto cb = callbackInfo.callback;
        auto u1 = callbackInfo.userdata1;
        auto u2 = callbackInfo.userdata2;

        return inst->futures.TrackEvent(
            callbackInfo.mode,
            [cb, u1, u2, rp, device]()
            {
                const bool valid = rp && !rp->invalid;
                const bool lost = device && device->destroyed;
                WGPUCreatePipelineAsyncStatus status = WGPUCreatePipelineAsyncStatus_ValidationError;
                if (valid || lost)
                    status = WGPUCreatePipelineAsyncStatus_Success;
                else if (rp && rp->internalError)
                    status = WGPUCreatePipelineAsyncStatus_InternalError;
                cb(status, rp, {nullptr, 0}, u1, u2);
            });
    }

    WGPUCommandEncoder wgpuDeviceCreateCommandEncoder(WGPUDevice device, WGPUCommandEncoderDescriptor const *descriptor)
    {
        if (!DeviceCanCreate(device, descriptor, "wgpuDeviceCreateCommandEncoder", false))
            return nullptr;
        if (descriptor &&
            !pwgpu::ValidateChainedStruct(
                device, descriptor->nextInChain, {},
                "wgpuDeviceCreateCommandEncoder",
                "WGPUCommandEncoderDescriptor"))
        {
            auto *bad = new WGPUCommandEncoderImpl();
            bad->device = device;
            bad->invalid = true;
            return bad;
        }
        auto *enc = new WGPUCommandEncoderImpl();
        enc->device = device;
        if (descriptor && descriptor->label.data)
            enc->label = pwgpu::ToString(descriptor->label);
        if (!device->peQueue)
        {
            enc->invalid = true;
            return enc;
        }

        // Acquire a pe::CommandBuffer from the device's queue and begin recording.
        pe::CommandBuffer *cmd = device->peQueue->AcquireCommandBuffer();
        cmd->Begin();
        enc->cmd = cmd;
        return enc;
    }

    WGPURenderBundleEncoder wgpuDeviceCreateRenderBundleEncoder(WGPUDevice device, WGPURenderBundleEncoderDescriptor const *descriptor)
    {
        if (!DeviceCanCreate(device, descriptor, "wgpuDeviceCreateRenderBundleEncoder", true))
            return nullptr;

        auto makeInvalid = [&](const char *msg)
        {
            if (msg)
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
            auto *rbe = new WGPURenderBundleEncoderImpl();
            rbe->device = device;
            rbe->invalid = true;
            device->refCount.fetch_add(1, std::memory_order_relaxed);
            return rbe;
        };

        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->nextInChain, {},
                "wgpuDeviceCreateRenderBundleEncoder",
                "WGPURenderBundleEncoderDescriptor"))
            return makeInvalid(nullptr);

        if (descriptor->colorFormatCount > 0 && !descriptor->colorFormats)
            return makeInvalid("createRenderBundleEncoder: colorFormatCount > 0 but colorFormats is null");

        if (descriptor->colorFormatCount > device->limits.maxColorAttachments)
            return makeInvalid("createRenderBundleEncoder: colorFormatCount > maxColorAttachments");

        bool hasAnyAttachment = false;
        for (size_t i = 0; i < descriptor->colorFormatCount; ++i)
        {
            WGPUTextureFormat cf = descriptor->colorFormats[i];
            if (cf == WGPUTextureFormat_Undefined)
                continue;
            hasAnyAttachment = true;

            {
                const bool tier1Rbe =
                    DeviceHasFeature(device, WGPUFeatureName_TextureFormatsTier1);
                if (pwgpu::IsDepthStencilFormat(cf) ||
                    (!pwgpu::IsRenderableFormat(cf) &&
                     !(tier1Rbe && pwgpu::IsRenderableFormatTier1(cf))))
                    return makeInvalid(
                        "createRenderBundleEncoder: colorFormats[i] is not color-renderable");
                if (cf == WGPUTextureFormat_RG11B10Ufloat &&
                    !DeviceHasFeature(device, WGPUFeatureName_RG11B10UfloatRenderable))
                    return makeInvalid(
                        "createRenderBundleEncoder: RG11B10Ufloat colorFormat requires "
                        "RG11B10UfloatRenderable feature");
            }
        }

        uint32_t colorBytesPerSample = pwgpu::ComputeBytesPerSampleFromFormats(
            descriptor->colorFormats, descriptor->colorFormatCount);
        if (colorBytesPerSample > device->limits.maxColorAttachmentBytesPerSample)
            return makeInvalid("createRenderBundleEncoder: colorAttachmentBytesPerSample exceeds limit");

        if (descriptor->depthStencilFormat != WGPUTextureFormat_Undefined)
        {
            hasAnyAttachment = true;
            if (!pwgpu::IsDepthStencilFormat(descriptor->depthStencilFormat))
                return makeInvalid("createRenderBundleEncoder: depthStencilFormat is not a depth-stencil format");
            if (descriptor->depthStencilFormat == WGPUTextureFormat_Depth32FloatStencil8 &&
                !DeviceHasFeature(device, WGPUFeatureName_Depth32FloatStencil8))
                return makeInvalid(
                    "createRenderBundleEncoder: depth32float-stencil8 requires depth32float-stencil8 feature");
        }

        if (!hasAnyAttachment)
            return makeInvalid("createRenderBundleEncoder: must have at least one color or depth-stencil attachment");

        auto *rbe = new WGPURenderBundleEncoderImpl();
        rbe->device = device;
        device->refCount.fetch_add(1, std::memory_order_relaxed);

        if (descriptor->label.data)
            rbe->label = pwgpu::ToString(descriptor->label);

        rbe->sampleCount = descriptor->sampleCount ? descriptor->sampleCount : 1;
        rbe->depthStencilFormat = descriptor->depthStencilFormat;
        rbe->depthReadOnly = descriptor->depthReadOnly;
        rbe->stencilReadOnly = descriptor->stencilReadOnly;

        for (size_t i = 0; i < descriptor->colorFormatCount; ++i)
            rbe->colorFormats.push_back(descriptor->colorFormats[i]);

        return rbe;
    }

    WGPUQuerySet wgpuDeviceCreateQuerySet(WGPUDevice device, WGPUQuerySetDescriptor const *descriptor)
    {
        if (!DeviceCanCreate(device, descriptor, "wgpuDeviceCreateQuerySet", true))
            return nullptr;

        auto makeInvalid = [&](const char *msg,
                               WGPUErrorType errorType = WGPUErrorType_Validation) -> WGPUQuerySet
        {
            if (msg)
                device->reportError(errorType, pwgpu::ToStringView(msg));
            auto *qs = new WGPUQuerySetImpl();
            qs->device = device;
            pwgpu::RetainDevice(device);
            qs->type = descriptor->type;
            // W3C §20.1.1: q.count is set from descriptor.count on the content
            // timeline before device-timeline validation may invalidate q.
            qs->count = descriptor->count;
            qs->invalid = true;
            if (descriptor->label.data)
                qs->label = pwgpu::ToString(descriptor->label);
            return qs;
        };

        if (!pwgpu::ValidateChainedStruct(
                device, descriptor->nextInChain, {},
                "wgpuDeviceCreateQuerySet", "WGPUQuerySetDescriptor"))
            return makeInvalid(nullptr);

        if (descriptor->count > 4096)
            return makeInvalid("createQuerySet: count exceeds maxQueryCount");

        switch (descriptor->type)
        {
        case WGPUQueryType_Occlusion:
            break;
        case WGPUQueryType_Timestamp:
            if (!DeviceHasFeature(device, WGPUFeatureName_TimestampQuery))
                return makeInvalid("createQuerySet: 'timestamp-query' feature not enabled");
            break;
        default:
            return makeInvalid("createQuerySet: unsupported query type");
        }

        pe::QueryPool *backendQueryPool = nullptr;
        if (descriptor->count > 0)
        {
            pwgpu::QueryBackendResult backend =
                pwgpu::CreateWebGPUQuerySetBackend(device, descriptor->type, descriptor->count);
            if (!backend.Succeeded())
                return makeInvalid(backend.message.c_str(), WGPUErrorType_OutOfMemory);
            backendQueryPool = backend.backendQueryPool;
        }

        auto *qs = new WGPUQuerySetImpl();
        qs->device = device;
        pwgpu::RetainDevice(device);
        qs->type = descriptor->type;
        qs->count = descriptor->count;
        qs->backendQueryPool = backendQueryPool;
        if (descriptor->label.data)
            qs->label = pwgpu::ToString(descriptor->label);
        return qs;
    }

    WGPU_EXPORT WGPUFeatureName wgpuTextureFormatRequiredFeature(WGPUTextureFormat format)
    {
        if (pwgpu::IsBCFormat(format))
            return WGPUFeatureName_TextureCompressionBC;
        if (pwgpu::IsETC2Format(format))
            return WGPUFeatureName_TextureCompressionETC2;
        if (pwgpu::IsASTCFormat(format))
            return WGPUFeatureName_TextureCompressionASTC;
        if (format == WGPUTextureFormat_Depth32FloatStencil8)
            return WGPUFeatureName_Depth32FloatStencil8;
        switch (format)
        {
        case WGPUTextureFormat_R16Unorm:
        case WGPUTextureFormat_R16Snorm:
        case WGPUTextureFormat_RG16Unorm:
        case WGPUTextureFormat_RG16Snorm:
        case WGPUTextureFormat_RGBA16Unorm:
        case WGPUTextureFormat_RGBA16Snorm:
            return WGPUFeatureName_TextureFormatsTier1;
        default:
            return (WGPUFeatureName)0;
        }
    }

    WGPU_EXPORT WGPUDevice wgpuTextureGetDevice(WGPUTexture texture)
    {
        if (!texture)
            return nullptr;
        return texture->device;
    }

} // extern "C"
