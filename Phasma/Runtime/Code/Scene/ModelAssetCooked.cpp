#include "Scene/ModelAssetCooked.h"
#include "Scene/ClusterGeometry.h"
#include "Scene/ModelAsset.h"
#include "Scene/Material.h"
#include "Scene/OpenPBRMaterial.h"
#include "Scene/PassInfoAsset.h"
#include "Scene/SceneNode.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "API/Vertex.h"
#include "Base/GamePack.h"
#include "Base/Path.h"

namespace pe
{
    namespace
    {
        // ".pemesh" binary layout. All fields little-endian; desktop (x86-64) and Android (arm64-v8a)
        // are both little-endian with identical IEEE-754 float and natural POD alignment, so the
        // vertex/index/aabb streams are a straight blit on both. The sizeof guards in the header catch
        // any future struct-layout change so a stale cooked file fails loudly instead of corrupting.
        constexpr char kMagic[4] = {'P', 'E', 'M', 'S'};
        constexpr uint32_t kLegacyVersion = 3;
        constexpr uint32_t kInterpolationVersion = 4;
        constexpr uint32_t kMarkerVersion = 6;
        constexpr uint32_t kPlanarSplineVersion = 7;
        constexpr uint32_t kClusterVersion = 8;
        constexpr uint32_t kMaterialDocumentVersion = 9;
        constexpr uint32_t kClusterPagesVersion = 10;
        constexpr uint32_t kAlphaCutClusterVersion = 11;
        constexpr uint32_t kVersion = kAlphaCutClusterVersion;
        constexpr int kTextureSlotCount = 5;

        bool ValidSkeletonHierarchy(const Skeleton &skeleton)
        {
            const int count = skeleton.GetBoneCount();
            for (int i = 0; i < count; ++i)
            {
                const int parent = skeleton.bones[i].parentIndex;
                if (parent < -1 || parent >= count || parent == i)
                    return false;
            }
            for (int i = 0; i < count; ++i)
            {
                int bone = skeleton.bones[i].parentIndex;
                for (int depth = 0; bone >= 0 && depth < count; ++depth)
                    bone = skeleton.bones[bone].parentIndex;
                if (bone >= 0)
                    return false;
            }
            return true;
        }

        static_assert(static_cast<int>(TextureType::Emissive) + 1 == kTextureSlotCount);

        enum StreamFormat : uint32_t
        {
            Stream_PbrVertex = 0,   // Vertex            (gbuffer / PBR)
            Stream_ShadowPosUv = 1, // PositionUvVertex  (depth / shadows)
            Stream_AabbVertex = 2,  // AabbVertex        (debug bounds)
            Stream_IndexU32 = 3,    // uint32_t          (index buffer)
        };

#pragma pack(push, 1)
        struct Header
        {
            char magic[4];
            uint32_t version;
            uint32_t flags;
            uint32_t sizeofVertex;
            uint32_t sizeofPositionUv;
            uint32_t sizeofAabbVertex;
            uint32_t streamCount;
            uint32_t meshCount;
            uint32_t nodeCount;
            uint32_t materialCount;
            uint32_t boneCount;
            uint32_t clipCount;
        };

        struct StreamDesc
        {
            uint32_t formatId;
            uint32_t stride;
            uint32_t count;
            uint32_t byteLength;
        };

        struct MeshRecord
        {
            uint32_t vertexOffset;
            uint32_t verticesCount;
            uint32_t indexOffset;
            uint32_t indicesCount;
            uint32_t positionsOffset;
            uint64_t aabbVertexOffset;
            uint32_t aabbColor;
            float bbMin[3];
            float bbMax[3];
            int32_t renderType;
            uint8_t skinned;
            int32_t materialIndex;
        };

        struct MaterialScalarRecord
        {
            float baseColorFactor[4];
            float emissiveFactor[3];
            float metallic;
            float roughness;
            float alphaCutoff;
            float occlusionStrength;
            float normalScale;
            float transmissionFactor;
            float thicknessFactor;
            float attenuationDistance;
            float ior;
            float attenuationColor[3];
            int32_t renderType;
            uint8_t doubleSided;
            uint32_t textureMask;
        };

        struct BakedPageDiskRecord
        {
            uint64_t payloadOffset;
            uint64_t indexHash;
            uint64_t vertexPayloadOffset;
            uint32_t diskBytes;
            uint32_t rawIndexCount;
            uint32_t baseVertexIndex;
            uint32_t flags;
            uint32_t firstClusterInOrder;
            uint32_t clusterCount;
            uint32_t groupDepth;
            uint32_t vertexPayloadBytes;
            uint32_t uniqueVertexCount;
            uint32_t reserved;
        };
#pragma pack(pop)

        static_assert(sizeof(MaterialScalarRecord) == 85);
        static_assert(sizeof(BakedPageDiskRecord) == 64);

        struct CookedMaterialRecord
        {
            std::string name;
            MaterialScalarRecord scalars{};
            std::array<std::string, kTextureSlotCount> texturePaths{};
            std::array<std::string, kTextureSlotCount> textureKeys{}; // the files found for them
            std::string documentPath;
            std::string documentMaterial;
        };

        // --- byte buffer writer ---
        struct ByteWriter
        {
            std::vector<uint8_t> bytes;

            void Raw(const void *data, size_t size)
            {
                const uint8_t *p = static_cast<const uint8_t *>(data);
                bytes.insert(bytes.end(), p, p + size);
            }
            template <typename T>
            void Pod(const T &value) { Raw(&value, sizeof(T)); }
            void String(const std::string &value)
            {
                uint32_t len = static_cast<uint32_t>(value.size());
                Pod(len);
                if (len)
                    Raw(value.data(), len);
            }
        };

        // --- byte buffer reader ---
        struct ByteReader
        {
            const uint8_t *data;
            size_t size;
            size_t cursor = 0;
            bool ok = true;

            bool Raw(void *dst, size_t n)
            {
                if (!ok || cursor + n > size)
                {
                    ok = false;
                    return false;
                }
                std::memcpy(dst, data + cursor, n);
                cursor += n;
                return true;
            }
            template <typename T>
            bool Pod(T &value) { return Raw(&value, sizeof(T)); }
            const uint8_t *View(size_t n)
            {
                if (!ok || cursor + n > size)
                {
                    ok = false;
                    return nullptr;
                }
                const uint8_t *p = data + cursor;
                cursor += n;
                return p;
            }
            bool String(std::string &value)
            {
                uint32_t len = 0;
                if (!Pod(len))
                    return false;

                value.clear();
                if (len == 0)
                    return true;

                const uint8_t *p = View(len);
                if (!p)
                    return false;
                value.assign(reinterpret_cast<const char *>(p), len);
                return true;
            }
        };

        template <class T>
        void WriteClusterArray(ByteWriter &writer, const std::vector<T> &values)
        {
            writer.Pod(static_cast<uint32_t>(values.size()));
            if (!values.empty())
                writer.Raw(values.data(), values.size() * sizeof(T));
        }

        template <class T>
        bool ReadClusterArray(ByteReader &reader, std::vector<T> &values)
        {
            uint32_t count = 0;
            if (!reader.Pod(count) || count > (reader.size - reader.cursor) / sizeof(T))
                return false;
            values.resize(count);
            return count == 0 || reader.Raw(values.data(), values.size() * sizeof(T));
        }

        template <typename T>
        struct LegacyAnimationKey
        {
            float time;
            T value;
        };

        void WriteAnimationValue(ByteWriter &w, const vec3 &value)
        {
            w.Pod(value.x);
            w.Pod(value.y);
            w.Pod(value.z);
        }

        void WriteAnimationValue(ByteWriter &w, const quat &value)
        {
            w.Pod(value.w);
            w.Pod(value.x);
            w.Pod(value.y);
            w.Pod(value.z);
        }

        bool ReadAnimationValue(ByteReader &r, vec3 &value)
        {
            return r.Pod(value.x) && r.Pod(value.y) && r.Pod(value.z);
        }

        bool ReadAnimationValue(ByteReader &r, quat &value)
        {
            return r.Pod(value.w) && r.Pod(value.x) && r.Pod(value.y) && r.Pod(value.z);
        }

        template <typename T>
        void WriteKeys(ByteWriter &w, const std::vector<AnimationKey<T>> &keys)
        {
            uint32_t count = static_cast<uint32_t>(keys.size());
            w.Pod(count);
            for (const AnimationKey<T> &key : keys)
            {
                w.Pod(key.time);
                WriteAnimationValue(w, key.value);
                const uint8_t interpolation = static_cast<uint8_t>(key.interpolation);
                w.Pod(interpolation);
            }
        }

        template <typename T>
        bool ReadKeys(ByteReader &r, uint32_t version, std::vector<AnimationKey<T>> &keys)
        {
            uint32_t count = 0;
            if (!r.Pod(count))
                return false;

            static_assert(std::is_trivially_copyable_v<T>);
            static_assert(std::is_trivially_copyable_v<LegacyAnimationKey<T>>);
            static_assert(std::is_same_v<T, vec3> || std::is_same_v<T, quat>);
            constexpr size_t valueSize = sizeof(float) * (std::is_same_v<T, vec3> ? 3 : 4);
            const size_t bytesPerKey = version == kLegacyVersion
                                           ? sizeof(LegacyAnimationKey<T>)
                                           : sizeof(float) + valueSize + sizeof(uint8_t);
            if (count > (r.size - r.cursor) / bytesPerKey)
                return false;

            keys.resize(count);
            if (version == kLegacyVersion)
            {
                std::vector<LegacyAnimationKey<T>> legacyKeys(count);
                if (count && !r.Raw(legacyKeys.data(), static_cast<size_t>(count) * sizeof(LegacyAnimationKey<T>)))
                    return false;
                for (size_t i = 0; i < legacyKeys.size(); i++)
                    keys[i] = {legacyKeys[i].time, legacyKeys[i].value, AnimationInterpolation::Linear};
                return true;
            }

            for (AnimationKey<T> &key : keys)
            {
                uint8_t interpolation = 0;
                if (!r.Pod(key.time) || !ReadAnimationValue(r, key.value) || !r.Pod(interpolation) ||
                    interpolation > static_cast<uint8_t>(AnimationInterpolation::Stepped))
                    return false;
                key.interpolation = static_cast<AnimationInterpolation>(interpolation);
            }
            return true;
        }

        std::string PathToUtf8String(const std::filesystem::path &path)
        {
            auto pathU8 = path.u8string();
            return std::string(reinterpret_cast<const char *>(pathU8.c_str()), pathU8.size());
        }

        std::filesystem::path PathFromUtf8String(const std::string &path)
        {
            return std::filesystem::path(reinterpret_cast<const char8_t *>(path.c_str()));
        }

        uint32_t TextureMaskBit(int slot)
        {
            return 1u << static_cast<uint32_t>(slot);
        }

        bool IsPortableRelativePath(const std::filesystem::path &path)
        {
            if (path.empty() || path.has_root_path())
                return false;

            const std::filesystem::path normalized = path.lexically_normal();
            auto it = normalized.begin();
            return it != normalized.end() && *it != "..";
        }

        bool IsEmbeddedTextureName(const std::string &name)
        {
            return name.empty() || name[0] == '*' || name.rfind("Embedded_", 0) == 0;
        }

        std::filesystem::path NormalizeExistingPath(const std::filesystem::path &path)
        {
            std::error_code ec;
            std::filesystem::path normalized = std::filesystem::weakly_canonical(path, ec);
            if (!ec)
                return normalized;

            ec.clear();
            normalized = std::filesystem::absolute(path, ec);
            if (!ec)
                return normalized.lexically_normal();

            return path.lexically_normal();
        }

        std::filesystem::path MakeCookedTextureRelativePath(const std::filesystem::path &texturePath,
                                                            const std::filesystem::path &sourceDir)
        {
            std::error_code ec;
            std::filesystem::path relativePath;
            if (!sourceDir.empty())
                relativePath = std::filesystem::relative(texturePath, sourceDir, ec);

            if (ec || !IsPortableRelativePath(relativePath))
                relativePath = texturePath.filename();

            return relativePath.lexically_normal();
        }

        bool CopyCookedTexture(const std::filesystem::path &sourcePath,
                               const std::filesystem::path &outputDir,
                               const std::filesystem::path &relativePath)
        {
            if (sourcePath.empty() || relativePath.empty())
                return true;

            const std::filesystem::path dstPath = outputDir / relativePath;

            std::error_code ec;
            std::filesystem::create_directories(dstPath.parent_path(), ec);
            if (ec)
            {
                PE_WARN("[ModelAssetCooked] Failed to create texture directory '%s': %s",
                        PathToUtf8String(dstPath.parent_path()).c_str(), ec.message().c_str());
                return false;
            }

            ec.clear();
            if (std::filesystem::exists(dstPath, ec))
            {
                ec.clear();
                if (std::filesystem::equivalent(sourcePath, dstPath, ec) && !ec)
                    return true;
            }

            ec.clear();
            std::filesystem::copy_file(sourcePath, dstPath, std::filesystem::copy_options::overwrite_existing, ec);
            if (ec)
            {
                PE_WARN("[ModelAssetCooked] Failed to copy texture '%s' -> '%s': %s",
                        PathToUtf8String(sourcePath).c_str(), PathToUtf8String(dstPath).c_str(), ec.message().c_str());
                return false;
            }

            return true;
        }

        // Embedded textures (.glb) have no source file; recover the original encoded bytes from the
        // model and write them next to the .pemesh so the slot resolves like any external texture.
        std::string SerializeEmbeddedTexture(const ModelAsset &model,
                                             const std::string &imageName,
                                             const std::filesystem::path &outputDir,
                                             const std::string &stem,
                                             std::unordered_map<std::string, std::string> &written,
                                             bool &ok)
        {
            // An embedded texture shared across slots/materials is written once.
            auto cached = written.find(imageName);
            if (cached != written.end())
                return cached->second;

            std::vector<uint8_t> bytes;
            std::string ext;
            if (!model.GetEmbeddedTextureBytes(imageName, bytes, ext) || bytes.empty())
            {
                written[imageName] = {}; // remember the miss; load falls back to the default texture
                return {};
            }

            // Deterministic sibling file: <stem>_embedded<N>.<ext>  (imageName is "*N").
            std::string suffix = imageName;
            suffix.erase(0, 1);
            const std::filesystem::path relPath = stem + "_embedded" + suffix + "." + ext;
            const std::filesystem::path dstPath = outputDir / relPath;

            std::error_code ec;
            std::filesystem::create_directories(dstPath.parent_path(), ec);
            if (ec)
            {
                PE_WARN("[ModelAssetCooked] Failed to create embedded texture directory '%s': %s",
                        PathToUtf8String(dstPath.parent_path()).c_str(), ec.message().c_str());
                ok = false;
                return {};
            }

            FileSystem out(PathToUtf8String(dstPath), std::ios::out | std::ios::trunc | std::ios::binary);
            if (!out.IsOpen())
            {
                PE_WARN("[ModelAssetCooked] Failed to write embedded texture '%s'",
                        PathToUtf8String(dstPath).c_str());
                written[imageName] = {};
                return {};
            }
            if (!out.Write(reinterpret_cast<const char *>(bytes.data()), bytes.size()) || !out.Flush())
            {
                PE_WARN("[ModelAssetCooked] Failed while writing embedded texture '%s'",
                        PathToUtf8String(dstPath).c_str());
                std::filesystem::remove(dstPath, ec);
                ok = false;
                return {};
            }

            const std::string rel = relPath.generic_string();
            written[imageName] = rel;
            return rel;
        }

        std::string SerializeTexturePath(const Material &material,
                                         int slot,
                                         const std::filesystem::path &sourceDir,
                                         const std::filesystem::path &outputDir,
                                         const ModelAsset &model,
                                         const std::string &stem,
                                         std::unordered_map<std::string, std::string> &embeddedWritten,
                                         bool &ok)
        {
            if ((material.textureMask & TextureMaskBit(slot)) == 0)
                return {};

            Image *image = material.textures[slot].get();
            if (!image)
                return {};

            const std::string &imageName = image->GetName();
            if (IsEmbeddedTextureName(imageName))
            {
                // Embedded textures carry their aiScene index in the resource id ("*N"); the display
                // name is empty. Use the id so the model can recover the original encoded bytes.
                return SerializeEmbeddedTexture(model, image->GetResourceId(), outputDir, stem, embeddedWritten, ok);
            }

            std::filesystem::path texturePath = NormalizeExistingPath(PathFromUtf8String(imageName));
            std::error_code ec;
            if (!std::filesystem::is_regular_file(texturePath, ec) && !HasGamePackAsset(texturePath))
            {
                PE_WARN("[ModelAssetCooked] Texture path is not a file, deferring slot %d: %s",
                        slot, imageName.c_str());
                return {};
            }

            const std::filesystem::path relativePath = MakeCookedTextureRelativePath(texturePath, sourceDir);
            if (relativePath.empty())
                return {};

            ok = CopyCookedTexture(texturePath, outputDir, relativePath);
            if (!ok)
                return {};

            return relativePath.generic_string();
        }

        MaterialScalarRecord MakeScalarRecord(const Material &material)
        {
            MaterialScalarRecord rec{};
            rec.baseColorFactor[0] = material.baseColorFactor.r;
            rec.baseColorFactor[1] = material.baseColorFactor.g;
            rec.baseColorFactor[2] = material.baseColorFactor.b;
            rec.baseColorFactor[3] = material.baseColorFactor.a;
            rec.emissiveFactor[0] = material.emissiveFactor.r;
            rec.emissiveFactor[1] = material.emissiveFactor.g;
            rec.emissiveFactor[2] = material.emissiveFactor.b;
            rec.metallic = material.metallic;
            rec.roughness = material.roughness;
            rec.alphaCutoff = material.alphaCutoff;
            rec.occlusionStrength = material.occlusionStrength;
            rec.normalScale = material.normalScale;
            rec.transmissionFactor = material.transmissionFactor;
            rec.thicknessFactor = material.thicknessFactor;
            rec.attenuationDistance = material.attenuationDistance;
            rec.ior = material.ior;
            rec.attenuationColor[0] = material.attenuationColor.r;
            rec.attenuationColor[1] = material.attenuationColor.g;
            rec.attenuationColor[2] = material.attenuationColor.b;
            rec.renderType = static_cast<int32_t>(material.renderType);
            rec.doubleSided = material.doubleSided ? 1 : 0;
            rec.textureMask = material.textureMask;
            return rec;
        }

        void ApplyScalarRecord(Material &material, const MaterialScalarRecord &rec)
        {
            material.baseColorFactor = vec4(rec.baseColorFactor[0], rec.baseColorFactor[1], rec.baseColorFactor[2], rec.baseColorFactor[3]);
            material.emissiveFactor = vec3(rec.emissiveFactor[0], rec.emissiveFactor[1], rec.emissiveFactor[2]);
            material.metallic = rec.metallic;
            material.roughness = rec.roughness;
            material.alphaCutoff = rec.alphaCutoff;
            material.occlusionStrength = rec.occlusionStrength;
            material.normalScale = rec.normalScale;
            material.transmissionFactor = rec.transmissionFactor;
            material.thicknessFactor = rec.thicknessFactor;
            material.attenuationDistance = rec.attenuationDistance;
            material.ior = rec.ior;
            material.attenuationColor = vec3(rec.attenuationColor[0], rec.attenuationColor[1], rec.attenuationColor[2]);
            material.renderType = static_cast<RenderType>(rec.renderType);
            material.doubleSided = rec.doubleSided != 0;
            material.textureMask = rec.textureMask;
        }

        // Default white/normal material, mirroring Primitives::CreatePrimitiveModel so a cooked model
        // has valid shader inputs even when a serialized texture is missing or deferred.
        std::unique_ptr<Material> MakeDefaultMaterial(CommandBuffer *cmd)
        {
            auto &defaults = ModelAsset::GetDefaultResources(cmd);
            auto mat = std::make_unique<Material>();
            mat->name = "Cooked";
            mat->textures[static_cast<int>(TextureType::BaseColor)] = ResourceHandle<Image>::FromRaw(defaults.white);
            mat->textures[static_cast<int>(TextureType::Normal)] = ResourceHandle<Image>::FromRaw(defaults.normal);
            mat->textures[static_cast<int>(TextureType::MetallicRoughness)] = ResourceHandle<Image>::FromRaw(defaults.white);
            mat->textures[static_cast<int>(TextureType::Occlusion)] = ResourceHandle<Image>::FromRaw(defaults.white);
            mat->textures[static_cast<int>(TextureType::Emissive)] = ResourceHandle<Image>::FromRaw(defaults.black);
            for (auto &s : mat->samplers)
                s = defaults.sampler;
            mat->textureMask = 0;
            mat->metallic = 0.f;
            mat->roughness = 1.f;
            mat->occlusionStrength = 1.f;
            if (!mat->passInfoAsset)
                mat->passInfoAsset = ResourceManager::Get().Load<PassInfoAsset>(Path::RuntimeAssets + "PassInfo/standard_pbr.pass");
            mat->SyncParamsFromLegacy();
            return mat;
        }

        struct GamePackSlice
        {
            std::filesystem::path packFile;
            uint64_t offset = 0;
        };

        std::string CanonicalPackRoot(const std::string &root)
        {
            if (root.empty())
                return {};

            std::error_code ec;
            const std::filesystem::path canonical = std::filesystem::weakly_canonical(root, ec);
            std::string value = (ec ? std::filesystem::path(root).lexically_normal() : canonical.lexically_normal())
                                    .generic_string();

            if (!value.empty() && value.back() != '/')
                value.push_back('/');

            return value;
        }

        std::string NormalizePackRelativePath(std::string path)
        {
            std::replace(path.begin(), path.end(), '\\', '/');

            while (path.starts_with("./"))
                path.erase(0, 2);

            if (path.starts_with("Assets/"))
                path.erase(0, 7);

            const std::filesystem::path normalized = std::filesystem::path(path).lexically_normal();
            if (normalized.empty() || normalized.is_absolute())
                return {};

            for (const auto &part : normalized)
            {
                if (part == "..")
                    return {};
            }

            return normalized.generic_string();
        }

        bool StripPackRootPrefix(const std::string &value, const std::string &root, std::string &out)
        {
            if (root.empty() || value.size() <= root.size())
                return false;

            for (size_t i = 0; i < root.size(); ++i)
            {
                char a = value[i];
                char b = root[i];
#if defined(PE_WIN32)
                a = static_cast<char>(std::tolower(static_cast<unsigned char>(a)));
                b = static_cast<char>(std::tolower(static_cast<unsigned char>(b)));
#endif
                if (a != b)
                    return false;
            }

            out = value.substr(root.size());
            return true;
        }

        std::string ResolvePackEntryKey(const std::filesystem::path &path)
        {
            if (path.empty())
                return {};

            const std::filesystem::path normalizedPath = path.lexically_normal();
            if (!normalizedPath.is_absolute())
                return NormalizePackRelativePath(normalizedPath.generic_string());

            std::error_code ec;
            const std::filesystem::path canonical = std::filesystem::weakly_canonical(normalizedPath, ec);
            const std::string value = (ec ? normalizedPath : canonical.lexically_normal()).generic_string();

            std::string remainder;
            const std::string assetsRoot = CanonicalPackRoot(Path::Assets);
            if (StripPackRootPrefix(value, assetsRoot, remainder))
            {
                const std::string normalized = NormalizePackRelativePath(remainder);
                if (!normalized.empty())
                    return normalized;
            }

            const std::string runtimeRoot = CanonicalPackRoot(Path::RuntimeAssets);
            if (StripPackRootPrefix(value, runtimeRoot, remainder))
            {
                const std::string normalized = NormalizePackRelativePath(remainder);
                if (!normalized.empty())
                    return "RuntimeAssets/" + normalized;
            }

            return {};
        }

        struct PackEntrySpan
        {
            uint64_t offset = 0;
            uint64_t size = 0;
        };

        bool ReadGamePackDirectory(const std::filesystem::path &gamePackPath,
                                   uint64_t packFileSize,
                                   std::unordered_map<std::string, PackEntrySpan> &outEntries)
        {
            outEntries.clear();

            std::ifstream in(gamePackPath, std::ios::binary);
            if (!in.is_open())
                return false;

            constexpr std::array<char, 8> kPackMagic = {'P', 'E', 'P', 'A', 'K', '0', '1', '\0'};
            constexpr uint32_t kPackVersion = 1;
            constexpr uint32_t kPackMaxEntries = 100000;
            constexpr uint32_t kPackMaxPathLength = 4096;

            std::array<char, 8> magic{};
            uint32_t version = 0;
            uint32_t count = 0;
            const bool headerOk =
                in.read(magic.data(), magic.size()) &&
                in.read(reinterpret_cast<char *>(&version), sizeof(version)) &&
                in.read(reinterpret_cast<char *>(&count), sizeof(count)) &&
                magic == kPackMagic &&
                version == kPackVersion &&
                count <= kPackMaxEntries;

            if (!headerOk)
                return false;

            for (uint32_t i = 0; i < count; ++i)
            {
                uint32_t pathLen = 0;
                uint64_t dataSize = 0;
                uint64_t expectedHash = 0;
                if (!in.read(reinterpret_cast<char *>(&pathLen), sizeof(pathLen)) ||
                    !in.read(reinterpret_cast<char *>(&dataSize), sizeof(dataSize)) ||
                    !in.read(reinterpret_cast<char *>(&expectedHash), sizeof(expectedHash)) ||
                    pathLen == 0 ||
                    pathLen > kPackMaxPathLength)
                {
                    outEntries.clear();
                    return false;
                }

                std::string entryPath(pathLen, '\0');
                if (!in.read(entryPath.data(), pathLen))
                {
                    outEntries.clear();
                    return false;
                }

                entryPath = NormalizePackRelativePath(std::move(entryPath));
                const std::streamoff dataOffset = in.tellg();
                if (entryPath.empty() ||
                    dataOffset < 0 ||
                    static_cast<uint64_t>(dataOffset) > packFileSize ||
                    dataSize > packFileSize - static_cast<uint64_t>(dataOffset) ||
                    dataSize > static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()))
                {
                    outEntries.clear();
                    return false;
                }

                outEntries.emplace(entryPath, PackEntrySpan{static_cast<uint64_t>(dataOffset), dataSize});
                in.seekg(static_cast<std::streamoff>(dataSize), std::ios::cur);
                if (!in)
                {
                    outEntries.clear();
                    return false;
                }
            }

            return true;
        }

        bool ResolveGamePackSlice(const std::filesystem::path &assetPath,
                                  std::span<const uint8_t> expectedBlob,
                                  GamePackSlice &outSlice)
        {
            outSlice = {};

            if (!HasGamePack() || !IsGamePackManagedAsset(assetPath) || expectedBlob.size() < sizeof(Header))
                return false;

            const std::filesystem::path gamePackPath = std::filesystem::path(Path::Executable) / kGamePackFileName;
            std::error_code ec;
            const uint64_t packFileSize = std::filesystem::file_size(gamePackPath, ec);
            if (ec || packFileSize == 0ull)
                return false;

            struct PackIndexCache
            {
                std::mutex mutex;
                std::filesystem::path packPath;
                uint64_t packSize = 0;
                std::unordered_map<std::string, PackEntrySpan> entries;
            };

            static PackIndexCache s_cache;

            const std::string key = ResolvePackEntryKey(assetPath);
            if (key.empty())
                return false;

            PackEntrySpan found{};
            bool hasEntry = false;

            {
                std::lock_guard<std::mutex> lock(s_cache.mutex);

                if (s_cache.packPath != gamePackPath || s_cache.packSize != packFileSize)
                {
                    s_cache.packPath = gamePackPath;
                    s_cache.packSize = packFileSize;
                    ReadGamePackDirectory(gamePackPath, packFileSize, s_cache.entries);
                }

                const auto it = s_cache.entries.find(key);
                if (it != s_cache.entries.end())
                {
                    found = it->second;
                    hasEntry = true;
                }
            }

            // ponytail: if a future .pepack version compresses entries as a whole (size != expectedBlob.size()),
            // fall back cleanly to memoryFallback rather than failing load.
            if (!hasEntry || found.size != expectedBlob.size() ||
                found.offset > static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()))
            {
                return false;
            }

            std::ifstream verifyIn(gamePackPath, std::ios::binary);
            if (!verifyIn.is_open())
                return false;

            verifyIn.seekg(static_cast<std::streamoff>(found.offset), std::ios::beg);
            Header packHeader{};
            if (!verifyIn.read(reinterpret_cast<char *>(&packHeader), sizeof(packHeader)) ||
                std::memcmp(&packHeader, expectedBlob.data(), sizeof(Header)) != 0)
            {
                return false;
            }

            outSlice.packFile = gamePackPath;
            outSlice.offset = found.offset;
            return true;
        }

        struct PageVertexPackScratch
        {
            std::vector<uint32_t> visitedStamp;
            uint32_t stamp = 0u;
            std::vector<uint32_t> uniqueVertices;
            std::vector<ClusterPositionGPU> positions;
            std::vector<ClusterAttributeGPU> attributes;
        };

        bool AppendPageVertexPayload(const MeshInfo &mesh,
                                     std::span<const Vertex> vertices,
                                     std::span<const uint32_t> pageIndices,
                                     PageVertexPackScratch &scratch,
                                     std::vector<uint8_t> &outPayload,
                                     uint64_t &outRelOffset,
                                     uint32_t &outPayloadBytes,
                                     uint32_t &outUniqueCount)
        {
            outRelOffset = 0ull;
            outPayloadBytes = 0u;
            outUniqueCount = 0u;

            if (scratch.stamp == UINT32_MAX)
            {
                std::fill(scratch.visitedStamp.begin(), scratch.visitedStamp.end(), 0u);
                scratch.stamp = 0u;
            }
            ++scratch.stamp;

            scratch.uniqueVertices.clear();
            for (uint32_t idx : pageIndices)
            {
                if (idx >= mesh.verticesCount)
                    return false;

                if (scratch.visitedStamp[idx] != scratch.stamp)
                {
                    scratch.visitedStamp[idx] = scratch.stamp;
                    scratch.uniqueVertices.push_back(idx);
                }
            }

            if (scratch.uniqueVertices.empty())
                return true;

            std::sort(scratch.uniqueVertices.begin(), scratch.uniqueVertices.end());

            const float aabbMin[3] = {mesh.boundingBox.min.x, mesh.boundingBox.min.y, mesh.boundingBox.min.z};
            const float aabbMax[3] = {mesh.boundingBox.max.x, mesh.boundingBox.max.y, mesh.boundingBox.max.z};

            scratch.positions.clear();
            scratch.attributes.clear();
            scratch.positions.reserve(scratch.uniqueVertices.size());
            scratch.attributes.reserve(scratch.uniqueVertices.size());

            for (uint32_t vIdx : scratch.uniqueVertices)
            {
                const Vertex &v = vertices[mesh.vertexOffset + vIdx];
                scratch.positions.push_back(PackClusterPosition(v.position, v.tangent[3], aabbMin, aabbMax));
                scratch.attributes.push_back(PackClusterAttribute(v));
            }

            const size_t posBytes = scratch.positions.size() * sizeof(ClusterPositionGPU);
            const size_t attrBytes = scratch.attributes.size() * sizeof(ClusterAttributeGPU);
            const size_t idxMapBytes = scratch.uniqueVertices.size() * sizeof(uint32_t);
            const uint64_t totalBytes = static_cast<uint64_t>(posBytes + attrBytes + idxMapBytes);

            if (totalBytes > UINT32_MAX)
                return false;

            outRelOffset = static_cast<uint64_t>(outPayload.size());
            outPayloadBytes = static_cast<uint32_t>(totalBytes);
            outUniqueCount = static_cast<uint32_t>(scratch.uniqueVertices.size());

            const uint8_t *posPtr = reinterpret_cast<const uint8_t *>(scratch.positions.data());
            const uint8_t *attrPtr = reinterpret_cast<const uint8_t *>(scratch.attributes.data());
            const uint8_t *mapPtr = reinterpret_cast<const uint8_t *>(scratch.uniqueVertices.data());
            outPayload.insert(outPayload.end(), posPtr, posPtr + posBytes);
            outPayload.insert(outPayload.end(), attrPtr, attrPtr + attrBytes);
            outPayload.insert(outPayload.end(), mapPtr, mapPtr + idxMapBytes);
            return true;
        }

        bool IsClusterRenderType(RenderType renderType)
        {
            return renderType == RenderType::Opaque || renderType == RenderType::AlphaCut;
        }

        bool BakeMeshClusterPages(const MeshInfo &mesh,
                                  std::span<const Vertex> vertices,
                                  const ClusterGeometry &clusters,
                                  std::vector<BakedPageDiskRecord> &outRecords,
                                  std::vector<uint8_t> &outPayload)
        {
            outRecords.clear();
            outPayload.clear();

            if (clusters.clusters.empty())
                return true;

            if (mesh.vertexOffset > vertices.size() || mesh.verticesCount > vertices.size() - mesh.vertexOffset)
                return false;

            const ClusterBvhBuildResult bvh = BuildClusterBvh(clusters);
            if (bvh.clusterOrder.empty())
                return false;

            const ClusterPageLayout layout = BuildClusterPageLayout(clusters, bvh, false);
            if (layout.pages.empty())
                return false;

            std::vector<uint32_t> pageIndices;
            std::vector<uint8_t> encodedIndices;
            PageVertexPackScratch vtxScratch{};
            vtxScratch.visitedStamp.assign(mesh.verticesCount, 0u);

            outRecords.reserve(layout.pages.size());

            for (const PlannedClusterPage &planned : layout.pages)
            {
                pageIndices.clear();
                pageIndices.reserve(planned.rawIndexCount);

                for (uint32_t k = 0; k < planned.clusterCount; ++k)
                {
                    const uint32_t ci = bvh.clusterOrder[planned.firstClusterInOrder + k];
                    const GeometryCluster &cluster = clusters.clusters[ci];
                    pageIndices.insert(
                        pageIndices.end(),
                        clusters.indices.begin() + static_cast<std::ptrdiff_t>(cluster.indexOffset),
                        clusters.indices.begin() + static_cast<std::ptrdiff_t>(cluster.indexOffset + cluster.indexCount));
                }

                const uint64_t indexHash = HashClusterIndices(pageIndices);
                uint32_t baseVertexIndex = 0u;
                bool compressed = false;
                EncodeClusterPageIndices(pageIndices, encodedIndices, baseVertexIndex, compressed);

                if (encodedIndices.size() > UINT32_MAX)
                    return false;

                const uint64_t indexRelOffset = static_cast<uint64_t>(outPayload.size());
                outPayload.insert(outPayload.end(), encodedIndices.begin(), encodedIndices.end());

                uint64_t vertexRelOffset = 0ull;
                uint32_t vertexPayloadBytes = 0u;
                uint32_t uniqueVertexCount = 0u;

                if (!AppendPageVertexPayload(mesh,
                                             vertices,
                                             pageIndices,
                                             vtxScratch,
                                             outPayload,
                                             vertexRelOffset,
                                             vertexPayloadBytes,
                                             uniqueVertexCount))
                {
                    return false;
                }

                uint32_t flags = 0u;
                if (compressed)
                    flags |= kBakedPageFlagCompressed;
                if (uniqueVertexCount > 0u)
                    flags |= kBakedPageFlagHasVertices;
                if (planned.pinned)
                    flags |= kBakedPageFlagPinned;

                BakedPageDiskRecord rec{};
                rec.payloadOffset = indexRelOffset;
                rec.indexHash = indexHash;
                rec.vertexPayloadOffset = vertexRelOffset;
                rec.diskBytes = static_cast<uint32_t>(encodedIndices.size());
                rec.rawIndexCount = planned.rawIndexCount;
                rec.baseVertexIndex = baseVertexIndex;
                rec.flags = flags;
                rec.firstClusterInOrder = planned.firstClusterInOrder;
                rec.clusterCount = planned.clusterCount;
                rec.groupDepth = planned.groupDepth;
                rec.vertexPayloadBytes = vertexPayloadBytes;
                rec.uniqueVertexCount = uniqueVertexCount;
                rec.reserved = 0u;

                outRecords.push_back(rec);
            }

            return true;
        }
    } // namespace

    bool ModelAssetCooked::IsCookedPath(const std::filesystem::path &file)
    {
        std::string ext = file.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c)
                       { return static_cast<char>(std::tolower(c)); });
        return ext == kExtension;
    }

    bool ModelAssetCooked::IsCurrentVersion(const std::filesystem::path &file)
    {
        std::ifstream stream(file, std::ios::binary);
        Header header{};
        return stream.read(reinterpret_cast<char *>(&header), sizeof(header)) &&
               std::memcmp(header.magic, kMagic, sizeof(kMagic)) == 0 && header.version == kVersion;
    }

    bool ModelAssetCooked::WriteToFile(const ModelAsset *model, const std::filesystem::path &file, bool buildClusters)
    {
        if (!model)
            return false;

        std::filesystem::path path(file);
        const std::filesystem::path outputDir = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
        std::error_code ec;
        std::filesystem::create_directories(outputDir, ec);
        if (ec)
        {
            PE_WARN("[ModelAssetCooked] Failed to create output directory '%s': %s",
                    PathToUtf8String(outputDir).c_str(), ec.message().c_str());
            return false;
        }

        std::vector<std::pair<std::string, std::string>> documents;
        if (!model->WriteMaterialDocuments(outputDir / path.filename(), documents))
            return false;

        const std::vector<Vertex> &vertices = model->GetVertices();
        const std::vector<PositionUvVertex> &posUvs = model->GetPositionUvs();
        const std::vector<AabbVertex> &aabbs = model->GetAabbVertices();
        const std::vector<uint32_t> &indices = model->GetIndices();
        const std::vector<MeshInfo> &meshInfos = model->GetMeshInfos();
        const std::vector<NodeInfo> &nodeInfos = model->GetNodeInfos();
        const std::vector<std::unique_ptr<Material>> &materials = model->GetOwnedMaterials();
        const Skeleton &skeleton = model->GetSkeleton();
        const std::vector<AnimationClip> &animations = model->GetAnimations();
        if (!ValidSkeletonHierarchy(skeleton))
        {
            PE_WARN("[ModelAssetCooked] Refusing to write an invalid skeleton hierarchy: %s",
                    PathToUtf8String(path).c_str());
            return false;
        }
        const std::filesystem::path sourceDir = model->GetFilePath().empty()
                                                    ? std::filesystem::path()
                                                    : NormalizeExistingPath(model->GetFilePath().parent_path());

        // Map each owned material pointer to its index, so the per-mesh sharing structure survives.
        std::unordered_map<const Material *, int32_t> materialIndex;
        for (size_t i = 0; i < materials.size(); i++)
            materialIndex[materials[i].get()] = static_cast<int32_t>(i);

        // Re-saving a cluster-cooked model (Animator) keeps hierarchies that still fit their mesh. A mesh that became
        // skinned or changed its geometry drops them: the reader rejects the whole file otherwise.
        std::vector<ClusterGeometry> clusters(meshInfos.size());
        for (size_t i = 0; i < meshInfos.size(); ++i)
        {
            const MeshInfo &mesh = meshInfos[i];
            if (mesh.skinned || !IsClusterRenderType(mesh.renderType) || !mesh.indicesCount)
                continue;
            if (mesh.clusters && ValidateClusterGeometry(*mesh.clusters, mesh.verticesCount))
            {
                clusters[i].groups = mesh.clusters->groups;
                clusters[i].clusters = mesh.clusters->clusters;
                clusters[i].indices = mesh.clusters->indices;
            }
            else if (buildClusters && mesh.vertexOffset <= vertices.size() && mesh.verticesCount <= vertices.size() - mesh.vertexOffset &&
                     mesh.indexOffset <= indices.size() && mesh.indicesCount <= indices.size() - mesh.indexOffset)
                clusters[i] = BuildClusterGeometry({vertices.data() + mesh.vertexOffset, mesh.verticesCount},
                                                   {indices.data() + mesh.indexOffset, mesh.indicesCount});
            if (!ValidateClusterGeometry(clusters[i], mesh.verticesCount))
                return false;
        }

        ByteWriter w;

        Header header{};
        std::memcpy(header.magic, kMagic, 4);
        header.version = kVersion;
        header.flags = 0;
        header.sizeofVertex = static_cast<uint32_t>(sizeof(Vertex));
        header.sizeofPositionUv = static_cast<uint32_t>(sizeof(PositionUvVertex));
        header.sizeofAabbVertex = static_cast<uint32_t>(sizeof(AabbVertex));
        header.streamCount = 4;
        header.meshCount = static_cast<uint32_t>(meshInfos.size());
        header.nodeCount = static_cast<uint32_t>(nodeInfos.size());
        header.materialCount = static_cast<uint32_t>(materials.size());
        header.boneCount = static_cast<uint32_t>(skeleton.bones.size());
        header.clipCount = static_cast<uint32_t>(animations.size());
        w.Pod(header);

        auto streamDesc = [](uint32_t fmt, size_t stride, size_t count)
        {
            StreamDesc d{};
            d.formatId = fmt;
            d.stride = static_cast<uint32_t>(stride);
            d.count = static_cast<uint32_t>(count);
            d.byteLength = static_cast<uint32_t>(stride * count);
            return d;
        };
        w.Pod(streamDesc(Stream_PbrVertex, sizeof(Vertex), vertices.size()));
        w.Pod(streamDesc(Stream_ShadowPosUv, sizeof(PositionUvVertex), posUvs.size()));
        w.Pod(streamDesc(Stream_AabbVertex, sizeof(AabbVertex), aabbs.size()));
        w.Pod(streamDesc(Stream_IndexU32, sizeof(uint32_t), indices.size()));

        // GPU-ready blobs, in stream-descriptor order.
        w.Raw(vertices.data(), vertices.size() * sizeof(Vertex));
        w.Raw(posUvs.data(), posUvs.size() * sizeof(PositionUvVertex));
        w.Raw(aabbs.data(), aabbs.size() * sizeof(AabbVertex));
        w.Raw(indices.data(), indices.size() * sizeof(uint32_t));

        // Mesh table.
        for (const MeshInfo &mi : meshInfos)
        {
            MeshRecord rec{};
            rec.vertexOffset = mi.vertexOffset;
            rec.verticesCount = mi.verticesCount;
            rec.indexOffset = mi.indexOffset;
            rec.indicesCount = mi.indicesCount;
            rec.positionsOffset = mi.positionsOffset;
            rec.aabbVertexOffset = static_cast<uint64_t>(mi.aabbVertexOffset);
            rec.aabbColor = mi.aabbColor;
            rec.bbMin[0] = mi.boundingBox.min.x;
            rec.bbMin[1] = mi.boundingBox.min.y;
            rec.bbMin[2] = mi.boundingBox.min.z;
            rec.bbMax[0] = mi.boundingBox.max.x;
            rec.bbMax[1] = mi.boundingBox.max.y;
            rec.bbMax[2] = mi.boundingBox.max.z;
            rec.renderType = static_cast<int32_t>(mi.renderType);
            rec.skinned = mi.skinned ? 1 : 0;
            auto it = materialIndex.find(mi.material);
            rec.materialIndex = it != materialIndex.end() ? it->second : -1;
            w.Pod(rec);
        }

        // Node table.
        for (int i = 0; i < static_cast<int>(nodeInfos.size()); i++)
        {
            const NodeInfo &ni = nodeInfos[i];
            int32_t parent = ni.parent;
            int32_t nodeToMesh = model->GetNodeMesh(i);
            w.Pod(parent);
            w.Raw(&ni.localMatrix, sizeof(float) * 16);
            w.Pod(nodeToMesh);
            w.String(ni.name);
        }

        // Material table. MeshRecord::materialIndex points into this table.
        const std::string stem = PathToUtf8String(path.stem());
        std::unordered_map<std::string, std::string> embeddedWritten; // dedup embedded-texture writes
        size_t materialIndexInTable = 0;
        for (const auto &materialPtr : materials)
        {
            Material defaultMaterial;
            const Material &material = materialPtr ? *materialPtr : defaultMaterial;
            w.String(material.name);
            w.Pod(MakeScalarRecord(material));

            for (int slot = 0; slot < kTextureSlotCount; slot++)
            {
                bool copyOk = true;
                const std::string relPath =
                    SerializeTexturePath(material, slot, sourceDir, outputDir, *model, stem, embeddedWritten, copyOk);
                if (!copyOk)
                    return false;
                w.String(relPath);
            }

            const auto &document = documents.at(materialIndexInTable++);
            w.String(document.first);
            w.String(document.second);
        }

        // Skeleton table (v3+): rootTransform + bones. v7 adds the planar flag and per-bone spline metadata.
        // boneNameToIndex is rebuilt from names on load.
        if (header.boneCount > 0)
        {
            w.Raw(&skeleton.rootTransform, sizeof(float) * 16);
            const uint8_t planar2D = skeleton.planar2D ? 1 : 0;
            w.Pod(planar2D);
            for (const BoneInfo &bone : skeleton.bones)
            {
                w.String(bone.name);
                int32_t parentIndex = bone.parentIndex;
                w.Pod(parentIndex);
                w.Raw(&bone.offsetMatrix, sizeof(float) * 16);
                w.Raw(&bone.localBindTransform, sizeof(float) * 16);
                w.Raw(&bone.intermediatePrefix, sizeof(float) * 16);
                w.Pod(bone.length);
                const uint8_t spline = bone.spline ? 1 : 0;
                w.Pod(spline);
            }
        }

        // Animation table (v6): one clip per entry, each with per-bone TRS keyframe channels, an outgoing
        // interpolation mode per key, optional extracted root travel and the ruler markers. Vertex joint
        // indices/weights are already in the cooked PBR vertex stream.
        for (const AnimationClip &clip : animations)
        {
            w.String(clip.name);
            w.Pod(clip.duration);
            w.Pod(clip.ticksPerSecond);
            uint32_t channelCount = static_cast<uint32_t>(clip.channels.size());
            w.Pod(channelCount);
            for (const AnimationChannel &channel : clip.channels)
            {
                int32_t boneIndex = channel.boneIndex;
                w.Pod(boneIndex);
                WriteKeys(w, channel.positionKeys);
                WriteKeys(w, channel.rotationKeys);
                WriteKeys(w, channel.scaleKeys);
            }
            const bool hasRootMotion = !clip.rootMotion.Empty();
            int32_t rootMotionBone = hasRootMotion ? clip.rootMotion.boneIndex : -1;
            w.Pod(rootMotionBone);
            const std::vector<PositionKey> noRootMotion;
            WriteKeys(w, hasRootMotion ? clip.rootMotion.positionKeys : noRootMotion);
            uint32_t markerCount = static_cast<uint32_t>(clip.markers.size());
            w.Pod(markerCount);
            for (const ClipMarker &marker : clip.markers)
            {
                w.Pod(marker.time);
                w.String(marker.name);
            }
        }

        if (header.version >= kClusterVersion)
            for (const ClusterGeometry &meshClusters : clusters)
            {
                WriteClusterArray(w, meshClusters.groups);
                WriteClusterArray(w, meshClusters.clusters);
                WriteClusterArray(w, meshClusters.indices);
            }

        if (header.version >= kClusterPagesVersion)
        {
            for (size_t i = 0; i < meshInfos.size(); ++i)
            {
                std::vector<BakedPageDiskRecord> pageRecords;
                std::vector<uint8_t> pagePayload;

                if (!clusters[i].clusters.empty() &&
                    !BakeMeshClusterPages(meshInfos[i], vertices, clusters[i], pageRecords, pagePayload))
                {
                    return false;
                }

                const uint32_t pageCount = static_cast<uint32_t>(pageRecords.size());
                w.Pod(pageCount);

                if (pageCount == 0u)
                    continue;

                const uint64_t payloadBlobBytes = static_cast<uint64_t>(pagePayload.size());
                w.Pod(payloadBlobBytes);

                const uint64_t blobFileOffset =
                    static_cast<uint64_t>(w.bytes.size()) +
                    static_cast<uint64_t>(pageCount) * sizeof(BakedPageDiskRecord);

                for (BakedPageDiskRecord &rec : pageRecords)
                {
                    rec.payloadOffset += blobFileOffset;
                    if ((rec.flags & kBakedPageFlagHasVertices) != 0u)
                        rec.vertexPayloadOffset += blobFileOffset;
                }

                w.Raw(pageRecords.data(), pageRecords.size() * sizeof(BakedPageDiskRecord));
                if (!pagePayload.empty())
                    w.Raw(pagePayload.data(), pagePayload.size());
            }
        }

        auto pathU8 = path.u8string();
        std::string pathStr(reinterpret_cast<const char *>(pathU8.c_str()));
        std::filesystem::path tempPath = path;
        tempPath += ".tmp";
        FileSystem out(PathToUtf8String(tempPath), std::ios::out | std::ios::trunc | std::ios::binary);
        if (!out.IsOpen())
        {
            PE_WARN("[ModelAssetCooked] Failed to open temporary file for write: %s", pathStr.c_str());
            return false;
        }
        if (!out.Write(reinterpret_cast<const char *>(w.bytes.data()), w.bytes.size()) || !out.Flush())
        {
            out.Close();
            std::filesystem::remove(tempPath, ec);
            PE_WARN("[ModelAssetCooked] Failed while writing: %s", pathStr.c_str());
            return false;
        }
        out.Close();
        if (!FileSystem::ReplaceFile(tempPath, path))
        {
            std::filesystem::remove(tempPath, ec);
            PE_WARN("[ModelAssetCooked] Failed to replace cooked model: %s", pathStr.c_str());
            return false;
        }
        PE_INFO("[ModelAssetCooked] Cooked %u meshes, %zu verts, %zu indices, %u materials, %u bones, %u clips -> %s (%zu bytes)",
                header.meshCount, vertices.size(), indices.size(), header.materialCount, header.boneCount,
                header.clipCount, pathStr.c_str(), w.bytes.size());
        return true;
    }

    // A cooked file up to its GPU half.
    struct ModelAssetCooked::Parsed
    {
        std::unique_ptr<ModelAsset> model;
        Header header{};
        std::vector<int32_t> meshMaterialIndices;
        std::vector<int32_t> parents;
        std::vector<CookedMaterialRecord> materialRecords;

        Parsed() = default;
        Parsed(std::nullptr_t) {} // a bad file
        void FindTextures(const std::filesystem::path &file);
    };

    bool ModelAssetCooked::ReadAnimations(const std::filesystem::path &file, Skeleton &skeleton,
                                          std::vector<AnimationClip> &clips)
    {
        const std::unique_ptr<ModelAsset> model = Parse(file).model;
        if (!model)
            return false;
        skeleton = model->m_skeleton;
        clips = std::move(model->m_animations);
        return true;
    }

    void ModelAssetCooked::Parsed::FindTextures(const std::filesystem::path &file)
    {
        for (CookedMaterialRecord &record : materialRecords)
        {
            const char *name = record.name.empty() ? "Cooked" : record.name.c_str();
            for (int slot = 0; slot < kTextureSlotCount; slot++)
            {
                const std::string &relPathString = record.texturePaths[slot];
                if (relPathString.empty())
                    continue;

                const std::filesystem::path relPath = PathFromUtf8String(relPathString);
                if (!IsPortableRelativePath(relPath))
                {
                    PE_WARN("[ModelAssetCooked] Ignoring non-relative texture path for material '%s': %s",
                            name, relPathString.c_str());
                    continue;
                }

                std::filesystem::path texturePath = (file.parent_path() / relPath).lexically_normal();
                if (!AssetFileExists(texturePath))
                {
                    std::filesystem::path ddsPath = texturePath;
                    ddsPath.replace_extension(".dds");
                    if (ddsPath != texturePath && AssetFileExists(ddsPath))
                        texturePath = std::move(ddsPath);
                }

                if (!AssetFileExists(texturePath))
                {
                    PE_WARN("[ModelAssetCooked] Missing texture for material '%s': %s",
                            name, PathToUtf8String(texturePath).c_str());
                    continue;
                }

                record.textureKeys[slot] = PathToUtf8String(NormalizeExistingPath(texturePath));
            }
        }
    }

    PrefetchCache<std::shared_ptr<ModelAssetCooked::Parsed>> &ModelAssetCooked::PrefetchedModels()
    {
        static PrefetchCache<std::shared_ptr<Parsed>> cache;
        return cache;
    }

    void ModelAssetCooked::Prefetch(const std::filesystem::path &file)
    {
        const uint32_t lodCount = std::clamp(Settings::Get<SceneSettings>().lod_count, 1u, Mesh::kMaxLods);
        PrefetchedModels().Add(PathToUtf8String(file), [file, lodCount]()
                               {
            auto parsed = std::make_shared<Parsed>(Parse(file));
            if (!parsed->model)
                return parsed;
            parsed->FindTextures(file);
            for (const CookedMaterialRecord &record : parsed->materialRecords)
                for (const std::string &key : record.textureKeys)
                    if (!key.empty())
                        ModelAsset::PrefetchTexture(PathFromUtf8String(key));
            parsed->model->m_preparedLods = parsed->model->BuildLods(lodCount);
            parsed->model->m_preparedLodCount = lodCount;
            return parsed; });
    }

    void ModelAssetCooked::DropPrefetched()
    {
        PrefetchedModels().Clear();
    }

    ModelAssetCooked::Parsed ModelAssetCooked::Parse(const std::filesystem::path &file)
    {
        if (!AssetFileExists(file))
        {
            PE_WARN("[ModelAssetCooked] File not found: %s", file.generic_string().c_str());
            return nullptr;
        }

        auto pathU8 = file.u8string();
        std::string pathStr(reinterpret_cast<const char *>(pathU8.c_str()));
        FileSystem in(pathStr);
        if (!in.IsOpen())
        {
            PE_WARN("[ModelAssetCooked] Failed to open: %s", pathStr.c_str());
            return nullptr;
        }
        const bool fromPack = IsGamePackManagedAsset(file);
        std::vector<uint8_t> blob = in.ReadAllBytes();

        ByteReader r{blob.data(), blob.size()};
        Header header{};
        if (!r.Pod(header))
        {
            PE_WARN("[ModelAssetCooked] Truncated header: %s", pathStr.c_str());
            return nullptr;
        }
        if (std::memcmp(header.magic, kMagic, 4) != 0)
        {
            PE_WARN("[ModelAssetCooked] Bad magic for %s", pathStr.c_str());
            return nullptr;
        }
        if (header.version < kLegacyVersion || header.version > kVersion)
        {
            PE_WARN("[ModelAssetCooked] Unsupported version (got v%u, supported v%u-v%u) for %s; re-cook required",
                    header.version, kLegacyVersion, kVersion, pathStr.c_str());
            return nullptr;
        }
        if (header.sizeofVertex != sizeof(Vertex) ||
            header.sizeofPositionUv != sizeof(PositionUvVertex) ||
            header.sizeofAabbVertex != sizeof(AabbVertex))
        {
            PE_WARN("[ModelAssetCooked] Vertex ABI mismatch for %s (rebuild/re-cook required)", pathStr.c_str());
            return nullptr;
        }

        std::vector<StreamDesc> streams(header.streamCount);
        for (uint32_t i = 0; i < header.streamCount; i++)
            if (!r.Pod(streams[i]))
            {
                PE_WARN("[ModelAssetCooked] Truncated stream table: %s", pathStr.c_str());
                return nullptr;
            }

        ModelAsset *model = new ModelAsset();

        // Stream blobs, in descriptor order.
        for (const StreamDesc &s : streams)
        {
            const uint8_t *p = r.View(s.byteLength);
            if (!p)
            {
                PE_WARN("[ModelAssetCooked] Truncated stream blob: %s", pathStr.c_str());
                delete model;
                return nullptr;
            }
            switch (s.formatId)
            {
            case Stream_PbrVertex:
                model->m_vertices.resize(s.count);
                if (s.count)
                    std::memcpy(model->m_vertices.data(), p, s.byteLength);
                break;
            case Stream_ShadowPosUv:
                model->m_positionUvs.resize(s.count);
                if (s.count)
                    std::memcpy(model->m_positionUvs.data(), p, s.byteLength);
                break;
            case Stream_AabbVertex:
                model->m_aabbVertices.resize(s.count);
                if (s.count)
                    std::memcpy(model->m_aabbVertices.data(), p, s.byteLength);
                break;
            case Stream_IndexU32:
                model->m_indices.resize(s.count);
                if (s.count)
                    std::memcpy(model->m_indices.data(), p, s.byteLength);
                break;
            default:
                break; // unknown stream: skip (already advanced cursor)
            }
        }

        // Mesh table.
        std::vector<int32_t> meshMaterialIndices(header.meshCount, -1);
        model->m_meshInfos.resize(header.meshCount);
        for (uint32_t i = 0; i < header.meshCount; i++)
        {
            MeshRecord rec{};
            if (!r.Pod(rec))
            {
                PE_WARN("[ModelAssetCooked] Truncated mesh table: %s", pathStr.c_str());
                delete model;
                return nullptr;
            }
            MeshInfo &mi = model->m_meshInfos[i];
            mi.vertexOffset = rec.vertexOffset;
            mi.verticesCount = rec.verticesCount;
            mi.indexOffset = rec.indexOffset;
            mi.indicesCount = rec.indicesCount;
            mi.positionsOffset = rec.positionsOffset;
            mi.aabbVertexOffset = static_cast<size_t>(rec.aabbVertexOffset);
            mi.aabbColor = rec.aabbColor;
            mi.boundingBox.min = vec3(rec.bbMin[0], rec.bbMin[1], rec.bbMin[2]);
            mi.boundingBox.max = vec3(rec.bbMax[0], rec.bbMax[1], rec.bbMax[2]);
            mi.renderType = static_cast<RenderType>(rec.renderType);
            mi.skinned = rec.skinned != 0;
            mi.material = nullptr;
            meshMaterialIndices[i] = rec.materialIndex;
        }

        // Node table (parents resolved in a second pass; children derived from parents).
        std::vector<int32_t> parents(header.nodeCount, -1);
        for (uint32_t i = 0; i < header.nodeCount; i++)
        {
            int32_t parent = -1, nodeToMesh = -1;
            mat4 localMatrix(1.f);
            if (!r.Pod(parent) || !r.Raw(&localMatrix, sizeof(float) * 16) || !r.Pod(nodeToMesh))
            {
                PE_WARN("[ModelAssetCooked] Truncated node table: %s", pathStr.c_str());
                delete model;
                return nullptr;
            }
            std::string name;
            if (!r.String(name))
            {
                PE_WARN("[ModelAssetCooked] Truncated node name table: %s", pathStr.c_str());
                delete model;
                return nullptr;
            }
            parents[i] = parent;
            model->CreateNode(name, -1, localMatrix, nodeToMesh);
        }

        std::vector<CookedMaterialRecord> materialRecords;
        materialRecords.resize(header.materialCount);
        for (uint32_t i = 0; i < header.materialCount; i++)
        {
            CookedMaterialRecord &record = materialRecords[i];
            if (!r.String(record.name) || !r.Pod(record.scalars))
            {
                PE_WARN("[ModelAssetCooked] Truncated material table: %s", pathStr.c_str());
                delete model;
                return nullptr;
            }

            for (int slot = 0; slot < kTextureSlotCount; slot++)
                if (!r.String(record.texturePaths[slot]))
                {
                    PE_WARN("[ModelAssetCooked] Truncated material texture table: %s", pathStr.c_str());
                    delete model;
                    return nullptr;
                }

            if (header.version >= kMaterialDocumentVersion)
            {
                const bool read = r.String(record.documentPath) && r.String(record.documentMaterial);
                const bool paired = record.documentPath.empty() == record.documentMaterial.empty();
                const auto documentPath = PathFromUtf8String(record.documentPath);
                const bool portable = record.documentPath.empty() || IsPortableRelativePath(documentPath);
                if (!read || !paired || !portable)
                {
                    PE_WARN("[ModelAssetCooked] Invalid material document reference: %s", pathStr.c_str());
                    delete model;
                    return nullptr;
                }
            }
        }

        // Skeleton (v3): rebuild m_skeleton; boneNameToIndex is derived from bone names. v7 carries planar splines.
        if (header.boneCount > 0)
        {
            if (!r.Raw(&model->m_skeleton.rootTransform, sizeof(float) * 16))
            {
                PE_WARN("[ModelAssetCooked] Truncated skeleton header: %s", pathStr.c_str());
                delete model;
                return nullptr;
            }
            if (header.version >= kPlanarSplineVersion)
            {
                uint8_t planar2D = 0;
                if (!r.Pod(planar2D) || planar2D > 1)
                {
                    PE_WARN("[ModelAssetCooked] Invalid planar skeleton flag: %s", pathStr.c_str());
                    delete model;
                    return nullptr;
                }
                model->m_skeleton.planar2D = planar2D != 0;
            }
            model->m_skeleton.bones.resize(header.boneCount);
            model->m_skeleton.boneNameToIndex.clear();
            for (uint32_t i = 0; i < header.boneCount; i++)
            {
                BoneInfo &bone = model->m_skeleton.bones[i];
                int32_t parentIndex = -1;
                if (!r.String(bone.name) || !r.Pod(parentIndex) ||
                    !r.Raw(&bone.offsetMatrix, sizeof(float) * 16) ||
                    !r.Raw(&bone.localBindTransform, sizeof(float) * 16) ||
                    !r.Raw(&bone.intermediatePrefix, sizeof(float) * 16))
                {
                    PE_WARN("[ModelAssetCooked] Truncated bone table: %s", pathStr.c_str());
                    delete model;
                    return nullptr;
                }
                if (header.version >= kPlanarSplineVersion)
                {
                    uint8_t spline = 0;
                    if (!r.Pod(bone.length) || !r.Pod(spline) || spline > 1 || !std::isfinite(bone.length) ||
                        bone.length < 0.f)
                    {
                        PE_WARN("[ModelAssetCooked] Invalid planar spline bone: %s", pathStr.c_str());
                        delete model;
                        return nullptr;
                    }
                    bone.spline = spline != 0;
                }
                bone.parentIndex = parentIndex;
                model->m_skeleton.boneNameToIndex[bone.name] = static_cast<int>(i);
            }
            if (!ValidSkeletonHierarchy(model->m_skeleton))
            {
                PE_WARN("[ModelAssetCooked] Invalid skeleton hierarchy: %s", pathStr.c_str());
                delete model;
                return nullptr;
            }
        }

        // Animation table: v3 keys load as Linear; v4 restores interpolation; v5 adds extracted root travel; v6 markers.
        model->m_animations.resize(header.clipCount);
        for (uint32_t i = 0; i < header.clipCount; i++)
        {
            AnimationClip &clip = model->m_animations[i];
            uint32_t channelCount = 0;
            if (!r.String(clip.name) || !r.Pod(clip.duration) || !r.Pod(clip.ticksPerSecond) || !r.Pod(channelCount))
            {
                PE_WARN("[ModelAssetCooked] Truncated animation clip header: %s", pathStr.c_str());
                delete model;
                return nullptr;
            }
            clip.channels.resize(channelCount);
            for (uint32_t c = 0; c < channelCount; c++)
            {
                AnimationChannel &channel = clip.channels[c];
                int32_t boneIndex = -1;
                if (!r.Pod(boneIndex) ||
                    !ReadKeys(r, header.version, channel.positionKeys) ||
                    !ReadKeys(r, header.version, channel.rotationKeys) ||
                    !ReadKeys(r, header.version, channel.scaleKeys))
                {
                    PE_WARN("[ModelAssetCooked] Truncated animation channel: %s", pathStr.c_str());
                    delete model;
                    return nullptr;
                }
                channel.boneIndex = boneIndex;
            }
            if (header.version > kInterpolationVersion)
            {
                int32_t rootMotionBone = -1;
                if (!r.Pod(rootMotionBone) || !ReadKeys(r, header.version, clip.rootMotion.positionKeys))
                {
                    PE_WARN("[ModelAssetCooked] Truncated root motion track: %s", pathStr.c_str());
                    delete model;
                    return nullptr;
                }
                clip.rootMotion.boneIndex = rootMotionBone;
                if (rootMotionBone < -1 || (rootMotionBone < 0 && !clip.rootMotion.positionKeys.empty()) ||
                    (rootMotionBone >= 0 && clip.rootMotion.positionKeys.empty()) ||
                    rootMotionBone >= static_cast<int32_t>(header.boneCount))
                {
                    PE_WARN("[ModelAssetCooked] Invalid root motion track: %s", pathStr.c_str());
                    delete model;
                    return nullptr;
                }
            }
            if (header.version >= kMarkerVersion)
            {
                uint32_t markerCount = 0;
                if (!r.Pod(markerCount) || markerCount > (r.size - r.cursor) / (sizeof(float) + sizeof(uint32_t)))
                {
                    PE_WARN("[ModelAssetCooked] Truncated marker table: %s", pathStr.c_str());
                    delete model;
                    return nullptr;
                }
                clip.markers.resize(markerCount);
                for (ClipMarker &marker : clip.markers)
                    if (!r.Pod(marker.time) || !r.String(marker.name) || !std::isfinite(marker.time))
                    {
                        PE_WARN("[ModelAssetCooked] Invalid marker: %s", pathStr.c_str());
                        delete model;
                        return nullptr;
                    }
            }
        }

        if (header.version >= kClusterVersion)
        {
            std::filesystem::path clusterDiskFile;
            uint64_t clusterDiskBaseOffset = 0ull;

            if (!fromPack && !file.empty())
            {
                clusterDiskFile = file;
            }
            else if (fromPack)
            {
                GamePackSlice packSlice{};
                if (ResolveGamePackSlice(file, blob, packSlice))
                {
                    clusterDiskFile = std::move(packSlice.packFile);
                    clusterDiskBaseOffset = packSlice.offset;
                }
            }

            for (MeshInfo &mesh : model->m_meshInfos)
            {
                auto clusters = std::make_shared<ClusterGeometry>();
                if (!ReadClusterArray(r, clusters->groups) || !ReadClusterArray(r, clusters->clusters))
                {
                    PE_WARN("[ModelAssetCooked] Invalid cluster hierarchy: %s", pathStr.c_str());
                    delete model;
                    return nullptr;
                }

                const uint64_t indicesPayloadOffset = static_cast<uint64_t>(r.cursor) + sizeof(uint32_t);
                const bool allowAlphaCutClusters = header.version >= kAlphaCutClusterVersion;
                const bool validClusterRenderType =
                    allowAlphaCutClusters ? IsClusterRenderType(mesh.renderType) : (mesh.renderType == RenderType::Opaque);
                if (!ReadClusterArray(r, clusters->indices) || !ValidateClusterGeometry(*clusters, mesh.verticesCount) ||
                    ((!clusters->clusters.empty()) && (mesh.skinned || !validClusterRenderType)))
                {
                    PE_WARN("[ModelAssetCooked] Invalid cluster hierarchy: %s", pathStr.c_str());
                    delete model;
                    return nullptr;
                }

                if (!clusters->clusters.empty())
                {
                    if (!clusterDiskFile.empty() && !clusters->indices.empty())
                    {
                        clusters->diskFile = clusterDiskFile;
                        clusters->diskBaseOffset = clusterDiskBaseOffset;
                        clusters->indicesFileOffset = clusterDiskBaseOffset + indicesPayloadOffset;
                    }

                    mesh.clusters = std::move(clusters);
                }
            }

            if (header.version >= kClusterPagesVersion)
            {
                for (MeshInfo &mesh : model->m_meshInfos)
                {
                    uint32_t pageCount = 0u;
                    if (!r.Pod(pageCount))
                    {
                        PE_WARN("[ModelAssetCooked] Truncated cluster page count: %s", pathStr.c_str());
                        delete model;
                        return nullptr;
                    }

                    if (pageCount == 0u)
                        continue;

                    if (!mesh.clusters || mesh.clusters->clusters.empty())
                    {
                        PE_WARN("[ModelAssetCooked] Cluster pages present without cluster geometry: %s", pathStr.c_str());
                        delete model;
                        return nullptr;
                    }

                    uint64_t payloadBlobBytes = 0ull;
                    if (!r.Pod(payloadBlobBytes) ||
                        pageCount > (r.size - r.cursor) / sizeof(BakedPageDiskRecord))
                    {
                        PE_WARN("[ModelAssetCooked] Truncated cluster page directory: %s", pathStr.c_str());
                        delete model;
                        return nullptr;
                    }

                    std::vector<BakedPageDiskRecord> diskRecords(pageCount);
                    if (!r.Raw(diskRecords.data(), static_cast<size_t>(pageCount) * sizeof(BakedPageDiskRecord)))
                    {
                        PE_WARN("[ModelAssetCooked] Truncated cluster page records: %s", pathStr.c_str());
                        delete model;
                        return nullptr;
                    }

                    const uint64_t blobStartOffset = static_cast<uint64_t>(r.cursor);
                    if (payloadBlobBytes > static_cast<uint64_t>(r.size - r.cursor) ||
                        payloadBlobBytes > static_cast<uint64_t>(std::numeric_limits<size_t>::max()) ||
                        !r.View(static_cast<size_t>(payloadBlobBytes)))
                    {
                        PE_WARN("[ModelAssetCooked] Truncated cluster page payload blob: %s", pathStr.c_str());
                        delete model;
                        return nullptr;
                    }

                    const uint64_t blobEndOffset = static_cast<uint64_t>(r.cursor);
                    const uint32_t totalClusters = static_cast<uint32_t>(mesh.clusters->clusters.size());
                    std::vector<BakedClusterPage> bakedPages;
                    bakedPages.reserve(pageCount);

                    for (const BakedPageDiskRecord &rec : diskRecords)
                    {
                        const bool validIndexSpan =
                            rec.diskBytes > 0u &&
                            rec.rawIndexCount > 0u &&
                            rec.rawIndexCount <= kClusterPageIndices &&
                            rec.payloadOffset >= blobStartOffset &&
                            rec.payloadOffset <= blobEndOffset &&
                            rec.diskBytes <= blobEndOffset - rec.payloadOffset;
                        const bool hasVertices = (rec.flags & kBakedPageFlagHasVertices) != 0u;
                        const bool validVertexSpan =
                            !hasVertices ||
                            (rec.uniqueVertexCount > 0u &&
                             rec.vertexPayloadBytes > 0u &&
                             rec.vertexPayloadOffset >= blobStartOffset &&
                             rec.vertexPayloadOffset <= blobEndOffset &&
                             rec.vertexPayloadBytes <= blobEndOffset - rec.vertexPayloadOffset);
                        const bool validClusterSpan =
                            rec.clusterCount > 0u &&
                            rec.firstClusterInOrder <= totalClusters &&
                            rec.clusterCount <= totalClusters - rec.firstClusterInOrder;

                        if (!validIndexSpan || !validVertexSpan || !validClusterSpan)
                        {
                            PE_WARN("[ModelAssetCooked] Invalid baked cluster page record: %s", pathStr.c_str());
                            delete model;
                            return nullptr;
                        }

                        BakedClusterPage page{};
                        page.payloadOffset = rec.payloadOffset;
                        page.diskBytes = rec.diskBytes;
                        page.rawIndexCount = rec.rawIndexCount;
                        page.baseVertexIndex = rec.baseVertexIndex;
                        page.flags = rec.flags;
                        page.indexHash = rec.indexHash;
                        page.firstClusterInOrder = rec.firstClusterInOrder;
                        page.clusterCount = rec.clusterCount;
                        page.groupDepth = rec.groupDepth;
                        page.vertexPayloadOffset = hasVertices ? rec.vertexPayloadOffset : 0ull;
                        page.vertexPayloadBytes = hasVertices ? rec.vertexPayloadBytes : 0u;
                        page.uniqueVertexCount = hasVertices ? rec.uniqueVertexCount : 0u;
                        bakedPages.push_back(page);
                    }

                    if (!mesh.clusters->diskFile.empty())
                        mesh.clusters->bakedPages = std::move(bakedPages);
                }
            }
        }

        Parsed parsed;
        parsed.model.reset(model);
        parsed.header = header;
        parsed.meshMaterialIndices = std::move(meshMaterialIndices);
        parsed.parents = std::move(parents);
        parsed.materialRecords = std::move(materialRecords);
        return parsed;
    }

    ModelAsset *ModelAssetCooked::Load(const std::filesystem::path &file)
    {
        std::shared_ptr<Parsed> parsed = PrefetchedModels().Take(PathToUtf8String(file)).value_or(nullptr);
        if (!parsed)
        {
            parsed = std::make_shared<Parsed>(Parse(file));
            if (parsed->model)
                parsed->FindTextures(file);
        }
        if (!parsed->model)
            return nullptr;
        ModelAsset *model = parsed->model.release();
        const Header &header = parsed->header;
        const auto &meshMaterialIndices = parsed->meshMaterialIndices;
        const auto &parents = parsed->parents;
        const auto &materialRecords = parsed->materialRecords;
        const std::string pathStr = PathToUtf8String(file);

        Queue *queue = RHII.GetMainQueue();
        if (!queue)
        {
            PE_WARN("[ModelAssetCooked] RHI main queue unavailable while loading materials: %s", pathStr.c_str());
            delete model;
            return nullptr;
        }

        CommandBuffer *cmd = queue->AcquireCommandBuffer();
        cmd->Begin();
        bool uploads = !ModelAsset::GetDefaultResources().sampler;

        model->ResetResources(cmd);
        model->m_materials.clear();
        model->m_materials.reserve(header.materialCount);

        std::unordered_map<std::string, ResourceHandle<Image>> loadedTextures;
        for (const CookedMaterialRecord &record : materialRecords)
        {
            auto material = MakeDefaultMaterial(cmd);
            material->name = record.name.empty() ? "Cooked" : record.name;
            ApplyScalarRecord(*material, record.scalars);

            for (int slot = 0; slot < kTextureSlotCount; slot++)
            {
                const std::string &textureKey = record.textureKeys[slot];
                if (textureKey.empty())
                    continue;

                ResourceHandle<Image> image;
                auto it = loadedTextures.find(textureKey);
                if (it != loadedTextures.end())
                {
                    image = it->second;
                }
                else
                {
                    const auto texturePath = PathFromUtf8String(textureKey);
                    uploads = uploads || !ResourceManager::Get().Find<Image>(ModelAsset::TextureKey(texturePath));
                    image = model->LoadTexture(cmd, texturePath);
                    loadedTextures[textureKey] = image;
                }

                if (image)
                    material->textures[slot] = image;
            }

            if (!material->passInfoAsset)
                material->passInfoAsset = ResourceManager::Get().Load<PassInfoAsset>(Path::RuntimeAssets + "PassInfo/standard_pbr.pass");
            material->SyncParamsFromLegacy();
            model->m_materials.push_back(std::move(material));
        }

        cmd->End();
        if (uploads) // else every picture was on the card already: nothing to wait for
        {
            queue->Submit(1, &cmd, nullptr, nullptr);
            cmd->Wait();
        }
        cmd->Return();

        for (size_t i = 0; i < materialRecords.size(); ++i)
        {
            const auto &record = materialRecords[i];
            if (record.documentPath.empty())
                continue;

            const auto documentPath = file.parent_path() / PathFromUtf8String(record.documentPath);
            std::string error;
            model->m_materials[i]->openpbrSource = LoadOpenPBRMaterial(
                PathToUtf8String(documentPath), record.documentMaterial, error);
        }

        for (uint32_t i = 0; i < header.meshCount; i++)
        {
            const int32_t materialIndex = meshMaterialIndices[i];
            if (materialIndex >= 0 && materialIndex < static_cast<int32_t>(model->m_materials.size()))
                model->m_meshInfos[i].material = model->m_materials[materialIndex].get();
        }

        for (uint32_t i = 0; i < header.nodeCount; i++)
            model->SetNodeParentIndex(static_cast<int>(i), parents[i]);
        model->RebuildNodeChildrenFromParents();

        model->m_verticesCount = static_cast<uint32_t>(model->m_vertices.size());
        model->m_indicesCount = static_cast<uint32_t>(model->m_indices.size());
        model->m_meshCount = header.meshCount;

        auto labelU8 = file.stem().u8string();
        model->SetLabel(std::string(reinterpret_cast<const char *>(labelU8.c_str())));
        model->m_filePath = file;

        PE_INFO("[ModelAssetCooked] Loaded %s: %u meshes, %zu verts, %zu indices",
                pathStr.c_str(), header.meshCount, model->m_vertices.size(), model->m_indices.size());
        return model;
    }
} // namespace pe
