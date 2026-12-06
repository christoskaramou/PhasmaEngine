#include "API/Shader.h"
#include "API/Shader_Internal.h"
#include "API/Descriptor.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#if defined(PE_VULKAN)
#include "API/Vulkan/VulkanShaderImpl.h"
#endif
#if defined(PE_WIN32)
#include "API/DX12/Dx12ShaderImpl.h"
#endif
#if defined(PE_WEB)
#include "API/WebGPU/WebGpuShaderImpl.h"
#endif

namespace pe
{
    namespace
    {
        ShaderCompiler s_compiler = ShaderCompiler::Dxc;

        std::vector<Shader *> &TrackedShaders()
        {
            static std::vector<Shader *> s_tracked;
            return s_tracked;
        }

        // Shaders are created on loader threads and destroyed on the main thread.
        std::mutex &TrackedShadersMutex()
        {
            static std::mutex s_mutex;
            return s_mutex;
        }

        Descriptor *GetDescriptorSafely(const std::vector<Descriptor *> &descriptors, size_t index)
        {
            return (index < descriptors.size()) ? descriptors[index] : nullptr;
        }

        // A texture + sampler pair reflects COMBINED in a stage that uses both halves and SAMPLED_IMAGE or SAMPLER in a
        // stage that uses one (DXIL drops the unused register): one combined descriptor serves every stage.
        bool AbsorbsPairHalf(PeBindingType combined, PeBindingType half)
        {
            return combined == PE_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER &&
                   (half == PE_DESCRIPTOR_TYPE_SAMPLED_IMAGE || half == PE_DESCRIPTOR_TYPE_SAMPLER);
        }

        Descriptor *MergeDescriptors(Descriptor *a, Descriptor *b)
        {
            if (!a)
                return b;
            if (!b)
                return a;
            if (a == b)
                return a;

            std::vector<DescriptorBindingInfo> mergedBindings = a->GetBindingInfos();
            const auto &bBindings = b->GetBindingInfos();
            for (const auto &bInfo : bBindings)
            {
                bool found = false;
                for (auto &aInfo : mergedBindings)
                {
                    if (aInfo.binding == bInfo.binding)
                    {
                        found = true;
                        if (AbsorbsPairHalf(bInfo.type, aInfo.type))
                        {
                            aInfo.type = bInfo.type;
                            aInfo.imageLayout = bInfo.imageLayout;
                        }
                        PE_ERROR_IF(aInfo.type != bInfo.type && !AbsorbsPairHalf(aInfo.type, bInfo.type),
                                    "Descriptor binding type mismatch during merge");
                        PE_ERROR_IF(aInfo.dxRegister != bInfo.dxRegister || aInfo.dxSpace != bInfo.dxSpace,
                                    "Descriptor binding DX12 register mismatch during merge");
                        PE_ERROR_IF(aInfo.structuredStride != bInfo.structuredStride,
                                    "Descriptor binding structured stride mismatch during merge");
                        aInfo.count = std::max(aInfo.count, bInfo.count);
                        if (bInfo.bindless && !aInfo.bindless)
                            aInfo.bindless = true;
#if defined(PE_WEB)
                        aInfo.webgpu = MergeWebGpuBindingFacts(aInfo.webgpu, bInfo.webgpu, aInfo.name);
#endif
                        break;
                    }
                }
                if (!found)
                    mergedBindings.push_back(bInfo);
            }

            PeShaderStageFlags mergedStage = a->GetStage() | b->GetStage();
            bool pushDesc = a->GetLayout()->IsPushDescriptor() || b->GetLayout()->IsPushDescriptor();
            Descriptor *merged = Descriptor::Create(mergedBindings, mergedStage, pushDesc, "merged_descriptor");

            Descriptor::Destroy(a);
            Descriptor::Destroy(b);
            return merged;
        }

        std::vector<Descriptor *> CombineDescriptors(const std::vector<Descriptor *> &a, const std::vector<Descriptor *> &b)
        {
            std::vector<Descriptor *> descriptors;
            const size_t maxSize = std::max(a.size(), b.size());
            descriptors.reserve(maxSize);
            for (size_t i = 0; i < maxSize; ++i)
            {
                auto *descA = GetDescriptorSafely(a, i);
                auto *descB = GetDescriptorSafely(b, i);
                descriptors.push_back(MergeDescriptors(descA, descB));
            }
            return descriptors;
        }

        void ValidateShaderStage(Shader *shader, PeShaderStageFlags expectedStage)
        {
            PE_ERROR_IF(shader->GetShaderStage() != expectedStage, "Invalid shader stage");
        }

        // `file` is already weakly_canonical, so its hash is the watcher's key and the CompileShaders payload.
        void WatchShaderFile(const std::string &file)
        {
            if (FileWatcher::Get(StringHash(file)))
                return;

            FileWatcher::Add(file, [](size_t fileEvent)
                             { EventSystem::PushEvent(EventType::CompileShaders, fileEvent); });
        }
    } // namespace

    Shader::Impl *CreateShaderImpl(Shader *owner, const ShaderDesc &desc, bool needsCompile)
    {
        if (RHII.GetApi() == PE_GRAPHICS_API_DX12)
        {
#if defined(PE_WIN32)
            if (needsCompile)
                return new Dx12ShaderImpl(owner, desc);

            std::vector<uint8_t> cached = owner->GetCache().ReadBytecodeFile();
            return new Dx12ShaderImpl(owner, cached);
#else
            PE_ERROR("[Shader] DX12 shader creation is Windows-only");
            return nullptr;
#endif
        }

        if (RHII.GetApi() == PE_GRAPHICS_API_WEBGPU)
        {
#if defined(PE_WEB)
            // The browser has no shader compiler: every module comes from the desktop bake (WebGPU spec decision 7).
            if (needsCompile)
            {
                const std::string message = "[Shader] no baked module for '" + desc.sourcePath + "' (entry '" +
                                            desc.entryPoint + "', key " +
                                            std::to_string(owner->GetCache().GetHash()) +
                                            "): bake it on desktop Vulkan with PHASMA_SPIRV_TARGET=1.2, then run "
                                            "tools/convert_web_shaders.py";
                Log::Error(message);
                throw ShaderVariantMissingError(message);
            }

            return new WebGpuShaderImpl(owner);
#else
            PE_ERROR("[Shader] WebGPU shaders exist only in the browser build");
            return nullptr;
#endif
        }

#if defined(PE_VULKAN)
        if (needsCompile)
            return new VulkanShaderImpl(owner, desc);

        std::vector<uint32_t> cached = owner->GetCache().ReadSpvFile();
        return new VulkanShaderImpl(owner, cached.data(), cached.size());
#else
        (void)needsCompile;
        PE_ERROR("CreateShaderImpl: unsupported graphics api %u", static_cast<uint32_t>(RHII.GetApi()));
        return nullptr;
#endif
    }

    Shader::Shader() = default;
    Shader::~Shader()
    {
        delete m_impl;
        m_impl = nullptr;
    }

    Shader *Shader::Create(const ShaderDesc &desc)
    {
        Shader *shader = new Shader();
        shader->m_entryName = desc.entryPoint;
        shader->m_stage = desc.stage;
        shader->m_localDefines = desc.defines;
        shader->m_type = desc.type;

        std::error_code ec;
        const std::string path = std::filesystem::weakly_canonical(desc.sourcePath, ec).generic_string();

        PE_ERROR_IF(!AssetFileExists(path), "[Shader] Source file does not exist: %s", desc.sourcePath.c_str());
        WatchShaderFile(path);
        shader->m_pathID = StringHash(path);

        Hash definesHash(GetGlobalDefinesHash());
        for (const Define &def : desc.defines)
        {
            definesHash.CombineString(def.name);
            definesHash.CombineString(def.value);
        }
        definesHash.CombineValue(static_cast<uint32_t>(desc.stage));

        shader->m_cache.Init(path, shader->m_entryName, definesHash.Value());
        for (const std::string &include : shader->m_cache.GetIncludes())
            WatchShaderFile(include);

        const bool needsCompile = shader->m_cache.ShaderNeedsCompile();
        if (needsCompile)
        {
            PE_INFO("[Shader] Compile(hlsl) -> source='%s' | path='%s' | path_hash=%llu | cache_hash=%llu | compiler=%s",
                    desc.sourcePath.c_str(), path.c_str(),
                    static_cast<unsigned long long>(shader->m_pathID),
                    static_cast<unsigned long long>(shader->m_cache.GetHash()),
                    UsesSlang(path) ? "slang" : "dxc"); // .slang sources compile with slangc under either option
        }

        try
        {
            shader->m_impl = CreateShaderImpl(shader, desc, needsCompile);
        }
        catch (...)
        {
            delete shader; // a browser miss is recoverable, so it must not leak the half-made shader
            throw;
        }

        shader->m_reflection.Init(shader);

        {
            std::lock_guard<std::mutex> lock(TrackedShadersMutex());
            TrackedShaders().push_back(shader);
        }
        return shader;
    }

    Shader *Shader::CreateFromBytecode(const ShaderBytecodeDesc &desc)
    {
        Shader *shader = new Shader();
        shader->m_entryName = desc.entryPoint;
        shader->m_stage = desc.stage;
        shader->m_type = ShaderCodeType::HLSL;
        shader->m_reflectionSource = desc.reflectionSource;

        const std::string debugName = desc.debugName.empty() ? "direct_bytecode_shader" : desc.debugName;
        shader->m_pathID = StringHash(debugName);
        PE_INFO("[Shader] Init(bytecode) -> name='%s' | hash=%llu",
                debugName.c_str(), static_cast<unsigned long long>(shader->m_pathID));

        if (RHII.GetApi() == PE_GRAPHICS_API_DX12)
        {
#if defined(PE_WIN32)
            PE_ERROR_IF(!desc.dxil || desc.dxilSizeBytes == 0,
                        "[Shader] Direct DX12 shader '%s' has no DXIL bytecode",
                        debugName.c_str());
            shader->m_cache.InitFromBytecode({reinterpret_cast<const char *>(desc.dxil), desc.dxilSizeBytes}, desc.entryPoint, desc.stage);
            std::vector<uint8_t> dxil(desc.dxil, desc.dxil + desc.dxilSizeBytes);
            shader->m_impl = new Dx12ShaderImpl(shader, std::move(dxil));
#else
            PE_ERROR("[Shader] DX12 bytecode shader creation is Windows-only");
#endif
        }
        else
        {
            PE_ERROR_IF(!desc.spirv || desc.spirvSizeBytes == 0 || (desc.spirvSizeBytes % sizeof(uint32_t)) != 0,
                        "[Shader] Direct Vulkan shader '%s' has invalid SPIR-V bytecode",
                        debugName.c_str());
            shader->m_cache.InitFromBytecode({reinterpret_cast<const char *>(desc.spirv), desc.spirvSizeBytes}, desc.entryPoint, desc.stage);
            const size_t wordCount = desc.spirvSizeBytes / sizeof(uint32_t);
            std::vector<uint32_t> spirv(wordCount);
            memcpy(spirv.data(), desc.spirv, desc.spirvSizeBytes);
#if defined(PE_VULKAN)
            shader->m_impl = new VulkanShaderImpl(shader, spirv.data(), spirv.size());
#else
            PE_ERROR("[Shader] '%s': SPIR-V bytecode shaders need the Vulkan backend", debugName.c_str());
#endif
        }

        shader->m_reflection.Init(shader);
        {
            std::lock_guard<std::mutex> lock(TrackedShadersMutex());
            TrackedShaders().push_back(shader);
        }
        return shader;
    }

    void Shader::Destroy(Shader *&shader)
    {
        if (!shader)
            return;

        {
            std::lock_guard<std::mutex> lock(TrackedShadersMutex());
            auto &tracked = TrackedShaders();
            tracked.erase(std::remove(tracked.begin(), tracked.end(), shader), tracked.end());
        }
        delete shader;
        shader = nullptr;
    }

    std::vector<Shader *> Shader::GetHandles()
    {
        std::lock_guard<std::mutex> lock(TrackedShadersMutex());
        return TrackedShaders();
    }

    void Shader::SetCompiler(ShaderCompiler compiler)
    {
        s_compiler = compiler;
    }

    ShaderCompiler Shader::GetCompiler()
    {
        return s_compiler;
    }

    bool Shader::UsesSlang(const std::string &sourcePath)
    {
        return GetCompiler() == ShaderCompiler::Slang || std::filesystem::path(sourcePath).extension() == ".slang";
    }

    void Shader::AddGlobalDefine(const std::string &name, const std::string &value)
    {
        for (auto &def : m_globalDefines)
        {
            if (def.name == name)
            {
                def.value = value;
                return;
            }
        }
        m_globalDefines.push_back({name, value});
    }

    uint64_t Shader::GetGlobalDefinesHash()
    {
        Hash hash;
        for (const Define &def : m_globalDefines)
        {
            hash.CombineString(def.name);
            hash.CombineString(def.value);
        }

        // Value(), not the size_t conversion: size_t is 32 bits on wasm32, and the browser must key like the bake.
        return hash.Value();
    }

    std::vector<Descriptor *> Shader::ReflectPassDescriptors(const PassInfo &passInfo)
    {
        Shader *comp = passInfo.pCompShader;
        Shader *vert = passInfo.pVertShader;
        Shader *task = passInfo.pTaskShader;
        Shader *mesh = passInfo.pMeshShader;
        Shader *frag = passInfo.pFragShader;
        Shader *rayGen = passInfo.acceleration.rayGen;
        const auto &miss = passInfo.acceleration.miss;
        const auto &hitGroups = passInfo.acceleration.hitGroups;

        if (rayGen)
        {
            std::vector<Descriptor *> descriptors;
            {
                auto desc = rayGen->GetReflection().GetDescriptors();
                descriptors = CombineDescriptors(descriptors, desc);
            }
            for (auto *shader : miss)
            {
                auto desc = shader->GetReflection().GetDescriptors();
                descriptors = CombineDescriptors(descriptors, desc);
            }
            for (auto &hitGroup : hitGroups)
            {
                if (hitGroup.closestHit)
                {
                    auto desc = hitGroup.closestHit->GetReflection().GetDescriptors();
                    descriptors = CombineDescriptors(descriptors, desc);
                }
                if (hitGroup.anyHit)
                {
                    auto desc = hitGroup.anyHit->GetReflection().GetDescriptors();
                    descriptors = CombineDescriptors(descriptors, desc);
                }
                if (hitGroup.intersection)
                {
                    auto desc = hitGroup.intersection->GetReflection().GetDescriptors();
                    descriptors = CombineDescriptors(descriptors, desc);
                }
            }
            return descriptors;
        }
        if (mesh)
        {
            ValidateShaderStage(mesh, PE_SHADER_STAGE_MESH_EXT);

            std::vector<Descriptor *> descriptors = mesh->GetReflection().GetDescriptors();
            if (task)
            {
                ValidateShaderStage(task, PE_SHADER_STAGE_TASK_EXT);
                auto taskDesc = task->GetReflection().GetDescriptors();
                descriptors = CombineDescriptors(descriptors, taskDesc);
            }
            if (frag)
            {
                ValidateShaderStage(frag, PE_SHADER_STAGE_FRAGMENT);
                auto fragDesc = frag->GetReflection().GetDescriptors();
                descriptors = CombineDescriptors(descriptors, fragDesc);
            }

            return descriptors;
        }
        if (vert && frag)
        {
            ValidateShaderStage(vert, PE_SHADER_STAGE_VERTEX);
            ValidateShaderStage(frag, PE_SHADER_STAGE_FRAGMENT);
            auto vertDesc = vert->GetReflection().GetDescriptors();
            auto fragDesc = frag->GetReflection().GetDescriptors();
            return CombineDescriptors(vertDesc, fragDesc);
        }
        if (vert)
        {
            ValidateShaderStage(vert, PE_SHADER_STAGE_VERTEX);
            return vert->GetReflection().GetDescriptors();
        }
        if (frag)
        {
            ValidateShaderStage(frag, PE_SHADER_STAGE_FRAGMENT);
            return frag->GetReflection().GetDescriptors();
        }
        if (comp)
        {
            ValidateShaderStage(comp, PE_SHADER_STAGE_COMPUTE);
            return comp->GetReflection().GetDescriptors();
        }

        PE_ERROR("[Shader] This state is not used in the current implementation");
        return {};
    }
} // namespace pe
