#include "CullingPass.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Render/SceneRendererHost.h"
#include "RenderPasses/VoxelHiZPyramidPass.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    namespace
    {
        // The VOXEL_HIZ variant's cbuffer: the shared test plus the screen tiles and depth of last frame's voxel edits.
        struct VoxelOcclusionUBO : OcclusionUBO
        {
            uint32_t rows[32];
            float nearestDamage;
            uint32_t padding[3];
        };

        static_assert(sizeof(VoxelOcclusionUBO) == 224);

        void MarkVoxelTiles(VoxelOcclusionUBO &ubo, vec2 lo, vec2 hi, float nearest)
        {
            const vec2 pad = 2.f / vec2(ubo.pyrWidth, ubo.pyrHeight);
            lo -= pad;
            hi += pad;
            const bool outsideX = lo.x > 1.f || hi.x < -1.f;
            const bool outsideY = lo.y > 1.f || hi.y < -1.f;
            if (outsideX || outsideY)
                return;

            auto tile = [](float x)
            { return static_cast<uint32_t>(std::clamp(x * 16.f + 16.f, 0.f, 31.f)); };
            const uint32_t columns = (UINT32_MAX << tile(lo.x)) & (UINT32_MAX >> (31 - tile(hi.x)));
            for (uint32_t y = tile(lo.y); y <= tile(hi.y); ++y)
                ubo.rows[y] |= columns;

            // Round outward for CPU vs raster projection and Vulkan's D24 fallback.
            const float depthPad = std::max(1.f / 16777215.f, nearest * 1e-5f);
            ubo.nearestDamage = std::max(ubo.nearestDamage, nearest + depthPad);
        }

        void MarkVoxelDamage(VoxelOcclusionUBO &ubo, const AABB &box)
        {
            vec2 lo(std::numeric_limits<float>::max());
            vec2 hi = -lo;
            vec2 clipMin = lo;
            vec2 clipMax = hi;
            float nearest = 0.f;
            float maxW = 0.f;
            bool behind = false;

            for (unsigned i = 0; i < 8; ++i)
            {
                const vec4 clip = ubo.viewProj * vec4(i & 1 ? box.max.x : box.min.x,
                                                      i & 2 ? box.max.y : box.min.y,
                                                      i & 4 ? box.max.z : box.min.z, 1.f);
                if (!std::isfinite(clip.w) || !std::isfinite(clip.x + clip.y + clip.z))
                {
                    ubo.mipCount = 0;
                    return;
                }

                clipMin = glm::min(clipMin, vec2(clip));
                clipMax = glm::max(clipMax, vec2(clip));
                if (clip.w <= 0.f)
                {
                    behind = true;
                    continue;
                }

                maxW = std::max(maxW, clip.w);
                const vec2 xy = vec2(clip) / clip.w;
                lo = glm::min(lo, xy);
                hi = glm::max(hi, xy);
                nearest = std::max(nearest, clip.z / clip.w);
            }

            if (maxW == 0.f)
                return;

            // Across the eye plane, x/w can diverge only towards the sign of x (likewise y).
            // A box wholly to one side can still spare the other side, or miss the screen.
            if (behind)
            {
                for (int axis = 0; axis < 2; ++axis)
                {
                    lo[axis] = clipMin[axis] > 0.f ? clipMin[axis] / maxW : -1.f;
                    hi[axis] = clipMax[axis] < 0.f ? clipMax[axis] / maxW : 1.f;
                }
                nearest = 1.f;
            }

            MarkVoxelTiles(ubo, lo, hi, nearest);
        }
    } // namespace

    void CullingPass::Init()
    {
        if (!m_sortPassInfo)
            m_sortPassInfo = std::make_unique<PassInfo>();
        AcquirePyramid();
    }

    void CullingPass::AcquirePyramid()
    {
        if (SceneRendererHost *rs = GetActiveSceneRendererHost())
            m_voxelHiZ = rs->GetRenderTarget("voxelHiZ");
        else
            m_voxelHiZ = nullptr;
    }

    bool CullingPass::VoxelOcclusionConfigured() const
    {
        Scene *scene = m_scene ? m_scene : GetActiveScene();
        if (!m_voxelHiZ || !scene || !scene->HasArenaVoxels())
            return false;

        const auto &gs = Settings::Get<SceneSettings>();
        if (!gs.occlusion_culling || IsFullRayTracing(gs.render_mode))
            return false;

        const auto *voxelHiZ = GetGlobalComponent<VoxelHiZPyramidPass>();
        return voxelHiZ && voxelHiZ->IsEnabled();
    }

    bool CullingPass::VoxelOcclusionActive() const
    {
        if (!VoxelOcclusionConfigured() || !m_scene || m_scene->GetMeshCount() == 0)
            return false;

        if (m_occlusionUniforms.empty())
            return false;

        const auto *voxelHiZ = GetGlobalComponent<VoxelHiZPyramidPass>();
        return voxelHiZ && voxelHiZ->HasValidHistoryFor(m_scene);
    }

    void CullingPass::UpdatePassInfo()
    {
        // VOXEL_HIZ compiles the voxel-only temporal occlusion test (binding 13/14). It is a no-op
        // at runtime unless the push flag enableVoxelOcclusion is set (a voxel pyramid was bound).
        RebuildComputePass(*m_passInfo, "Culling_pipeline", "Shaders/Compute/CullingCS.hlsl", {Define{"VOXEL_HIZ", "1"}});
        RebuildComputePass(*m_sortPassInfo, "BitonicSort_pipeline", "Shaders/Compute/BitonicSortCS.hlsl", {});
        m_clusterPasses.Rebuild("", {}, {});
    }

    void CullingPass::CreateUniforms(CommandBuffer *cmd)
    {
        (void)cmd;

        m_occlusionUniforms = CreateOcclusionUniforms(sizeof(VoxelOcclusionUBO), "VoxelOcclusion_uniform_buffer");
    }

    void CullingPass::Update()
    {
        AcquirePyramid();
        if (!m_scene || m_occlusionUniforms.empty())
            return;

        const auto *voxelHiZ = GetGlobalComponent<VoxelHiZPyramidPass>();
        const bool hasValidHistory = voxelHiZ && voxelHiZ->HasValidHistoryFor(m_scene);

        // The pyramid this frame samples was built last frame, so project AABBs with the exact
        // view-proj stored alongside it by VoxelHiZPyramidPass.
        VoxelOcclusionUBO ubo{};
        if (hasValidHistory && m_voxelHiZ)
        {
            static_cast<OcclusionUBO &>(ubo) = MakeOcclusionUBO(*m_voxelHiZ, voxelHiZ->GetLastWrittenViewProjection());

            const auto &damage = m_scene->m_uploadedVoxelDamage;
            if (damage.full)
                ubo.mipCount = 0;

            for (uint32_t i = 0; i < damage.count && ubo.mipCount; ++i)
                MarkVoxelDamage(ubo, damage.bounds[i]);
        }

        const uint32_t frame = RHII.GetFrameIndex();
        BufferRange range{};
        range.data = &ubo;
        range.size = ubo.mipCount ? sizeof(ubo) : sizeof(OcclusionUBO);
        range.offset = 0;
        m_occlusionUniforms[frame]->Copy(1, &range, false);
    }

    void CullingPass::DeclareInputs(RGBuilder &builder)
    {
        // Declare cross-frame history even before frame 0 writes it so pass-order validation still catches overwrites.
        if (VoxelOcclusionConfigured())
            builder.ReadCompute(m_voxelHiZ, true);

        // The frustum draw lists; their consumers read this counters buffer.
        if (Scene *scene = GetActiveScene())
            builder.WriteBuffer(scene->GetCullingCountersBuffer(RHII.GetFrameIndex()));
    }

    void CullingPass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_scene || m_scene->GetMeshCount() == 0)
            return;

        cmd->BeginDebugRegion("CullingPass");

        const uint32_t frame = RHII.GetFrameIndex();
        const bool voxelOcc = VoxelOcclusionActive();
        m_scene->DispatchCulling(cmd,
                                 m_passInfo.get(),
                                 m_sortPassInfo.get(),
                                 voxelOcc ? m_voxelHiZ : nullptr,
                                 voxelOcc ? m_occlusionUniforms[frame] : nullptr,
                                 m_clusterPasses.GetPipelines());

        cmd->EndDebugRegion();
    }

    void CullingPass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;
        AcquirePyramid();
    }

    void CullingPass::Destroy()
    {
        Shader::Destroy(m_passInfo->pCompShader);
        if (m_sortPassInfo)
        {
            Shader::Destroy(m_sortPassInfo->pCompShader);
            m_sortPassInfo.reset();
        }

        m_clusterPasses.Destroy();
        DestroyOcclusionUniforms(m_occlusionUniforms);
        m_voxelHiZ = nullptr;
    }
} // namespace pe
