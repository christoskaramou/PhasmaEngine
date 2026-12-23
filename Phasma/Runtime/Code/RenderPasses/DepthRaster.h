#pragma once

#include "RenderPasses/MeshDrawLists.h"
#include "RenderPasses/PassInfoUtils.h"

namespace pe
{
    class CommandBuffer;
    class Image;
    class OpenPBRMask;
    class PassInfo;
    class Scene;
    struct BlendState;
    struct PushConstants_DepthPass;

    struct DepthPipelineVariant
    {
        bool visibility = false;  // a visibility target exists, so pipelines write its payload
        bool openpbr = false;     // meshes may be deformed by a MaterialX module
        bool clusterPull = false; // streamed clusters: the vertex shader loads packed vertices
        bool subject = false;     // cutaway subjects only, depth only
    };

    void ConfigureDepthPipelines(SidedPassInfos &infos, const std::string &name, const DepthPipelineVariant &variant);

    // Integer visibility attachments overwrite; write=false preserves the prepass payload in the G-buffer.
    BlendState VisibilityBlendState(bool write);

    // Binds a mesh pipeline, the scene geometry and the constants of a depth draw.
    void BindDepthGeometry(CommandBuffer *cmd, PassInfo &pipeline, Scene &scene, const PushConstants_DepthPass &constants);

    // Every pipeline that puts scene geometry into the depth and visibility targets, and the draws made with them:
    // plain meshes, MaterialX masks and clusters (mesh shader, indexed draws or compute raster).
    // DepthPass and DepthLatePass differ only in the draw set and in what they keep of the targets.
    class DepthRaster
    {
    public:
        void Init(const std::shared_ptr<PassInfo> &meshPassInfo) { m_meshes.singleSided = meshPassInfo; }
        void Rebuild(const std::string &name, bool visibility, bool openpbr);
        bool IsBuiltFor(bool visibility, bool openpbr) const;
        void Destroy();
        void AppendTo(std::vector<PassInfo *> &passInfos) const;

        // `extra` is another mesh pipeline pair with the same descriptor sets.
        void UpdateDescriptors(Scene &scene, const MeshDrawLists &lists, const SidedPassInfos &extra = {});
        void InvalidateDescriptors() { m_lastGeometryVersion = ~0ull; }

        // Inside the pass that owns the depth and visibility attachments. clusterMeshShaders is the mode the scene
        // published with the mesh constants, not the setting: a late settings edit applies next frame.
        void Draw(CommandBuffer *cmd,
                  Scene &scene,
                  const Image &depth,
                  const PushConstants_DepthPass &constants,
                  const MeshDrawLists &lists,
                  const OpenPBRMask &masks,
                  bool clusterMeshShaders) const;

        // After it: the clusters too small for the hardware rasterizer.
        void RasterSmallClusters(CommandBuffer *cmd,
                                 Scene &scene,
                                 Image *depth,
                                 Image *visibility,
                                 const MeshDrawLists &lists,
                                 bool latePhase) const;

    private:
        enum class ClusterPath
        {
            None,
            MeshShader,
            VertexPull, // streamed clusters without mesh shaders
            Indexed,
        };

        ClusterPath SelectClusterPath(const Scene &scene, bool meshShaders) const;
        void RebuildClusterMeshShaders(const std::string &name);
        void RebuildSoftwareRaster(const std::string &name);
        void UpdateClusterMeshShaderDescriptors(Scene &scene, const MeshDrawLists &lists) const;
        void DrawClusterMeshTasks(CommandBuffer *cmd,
                                  const Scene &scene,
                                  const Image &depth,
                                  const PushConstants_DepthPass &constants,
                                  const MeshDrawLists &lists) const;

        SidedPassInfos m_meshes;
        SidedPassInfos m_clusterPull;
        SidedPassInfos m_clusterMeshShader;
        std::shared_ptr<PassInfo> m_swRaster;
        std::shared_ptr<PassInfo> m_swResolve;
        uint64_t m_lastGeometryVersion = ~0ull;
        bool m_visibility = false;
        bool m_openpbr = false;
    };
} // namespace pe
