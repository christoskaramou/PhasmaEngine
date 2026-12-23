#include "DepthPass.h"
#include "API/Command.h"
#include "Camera/Camera.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "Scene/Scene.h"
#include "Scene/ModelAsset.h"
#include "Scene/SceneAccess.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneRenderTargets.h"

namespace pe
{
    namespace
    {
        Cutaway s_cutaway;

        // Clip the centerline and its taper together, never project a hidden end to pixel (0, 0).
        bool ClipCutawayToNearPlane(const Camera &camera, Cutaway &cut)
        {
            const float nearPlane = camera.GetNearPlane();
            const vec3 forward = camera.GetFront();
            float za = dot(cut.a - camera.GetPosition(), forward);
            float zb = dot(cut.b - camera.GetPosition(), forward);
            if (std::max(za, zb) <= nearPlane)
                return false;

            if (zb < nearPlane)
            {
                std::swap(za, zb);
                std::swap(cut.a, cut.b);
                std::swap(cut.radiusA, cut.radiusB);
            }

            if (za < nearPlane)
            {
                const float t = (nearPlane - za) / (zb - za);
                cut.a += (cut.b - cut.a) * t;
                cut.radiusA += (cut.radiusB - cut.radiusA) * t;
            }

            return true;
        }

        // One end of the capsule: its pixel, the depth a little in front of it and its radius in pixels.
        vec4 ProjectCutawayEnd(const Camera &camera, const vec3 &point, float radius, float width, float height)
        {
            const mat4 viewProjection = camera.GetViewProjection();
            const vec4 clip = viewProjection * vec4(point, 1.0f);
            if (clip.w <= 0.0f)
                return vec4(0.0f, 0.0f, 0.0f, -1.0f);

            // ponytail: the front is a fixed 0.15 units toward the camera, so a mesh level with the capsule stays
            // whole; make it a Cutaway field when a caller needs another margin.
            const vec3 toCamera = camera.IsOrthographic() ? -camera.GetFront() : normalize(camera.GetPosition() - point);
            const vec4 front = viewProjection * vec4(point + toCamera * 0.15f, 1.0f);
            const vec4 side = viewProjection * vec4(point + camera.GetRight() * radius, 1.0f);
            const vec2 size(width, height);
            const vec2 pixel = (vec2(clip) / clip.w * 0.5f + 0.5f) * size;
            const vec2 sidePixel = (vec2(side) / side.w * 0.5f + 0.5f) * size;
            // Infinite reverse-Z: nothing can occlude a front at or before the near plane.
            const float depth = !camera.IsOrthographic() && front.w <= front.z ? 1.0f : front.z / front.w;
            return vec4(pixel, depth, length(sidePixel - pixel));
        }
    } // namespace

    void SetCutaway(const Cutaway &cutaway)
    {
        s_cutaway = cutaway;
    }

    CutawayConstants GetCutawayConstants(float width, float height)
    {
        CutawayConstants constants;
        Scene *scene = GetActiveScene();
        const bool on = s_cutaway.radiusA > 0.0f || s_cutaway.radiusB > 0.0f;
        if (!on || !scene || scene->GetCameras().empty())
            return constants;

        const Camera &camera = *scene->GetActiveCamera();
        Cutaway cut = s_cutaway;
        if (!camera.IsOrthographic() && !ClipCutawayToNearPlane(camera, cut))
            return constants;

        vec4 a = ProjectCutawayEnd(camera, cut.a, cut.radiusA, width, height);
        vec4 b = ProjectCutawayEnd(camera, cut.b, cut.radiusB, width, height);
        if (a.w < 0.0f || b.w < 0.0f)
            return constants;

        // Coverage uses A as the enabled flag and samples A for a collapsed axis.
        const vec2 axis = vec2(b) - vec2(a);
        if (dot(axis, axis) < 1e-6f)
        {
            if (!camera.IsOrthographic() && (a.z >= 1.0f || b.z >= 1.0f))
                a = a.z < b.z ? a : b;
            else if (b.w > a.w || (b.w == a.w && b.z < a.z))
                a = b;

            b = a;
        }
        else if (a.w == 0.0f)
            std::swap(a, b);

        if (a.w <= 0.0f)
            return constants;

        // The feather keeps its world width at the capsule's depth; the dither cell grows with the target so the
        // pattern reads the same at 1080p and 4K.
        const float pixelsPerUnit = std::max(a.w, b.w) / std::max(cut.radiusA, cut.radiusB);
        const float cell = std::max(1.0f, std::round(height / 1080.0f));
        constants.a = a;
        constants.b = b;
        constants.params = vec4(s_cutaway.feather * pixelsPerUnit,
                                1.0f / cell,
                                Settings::Get<SceneSettings>().reverse_depth ? 1.0f : -1.0f,
                                0.0f);
        return constants;
    }

    PushConstants_DepthPass MakeDepthPassConstants(const Scene &scene, const Image &depth)
    {
        PushConstants_DepthPass constants;
        constants.jointsCount = static_cast<uint32_t>(scene.GetMaxJointCount());
        constants.cutaway = GetCutawayConstants(depth.GetWidth_f(), depth.GetHeight_f());
        if (GetGlobalComponent<DepthPass>()->GetSubjectDepth())
            constants.cutaway.params.z = Settings::Get<SceneSettings>().reverse_depth ? 2.0f : -2.0f;

        constants.positionsOffset = static_cast<uint32_t>(scene.GetPositionsOffset());
        constants.cutaway.params.w = std::bit_cast<float>(static_cast<uint32_t>(scene.GetVerticesOffset()));
        return constants;
    }

    void DepthPass::SyncSubjectDepth(const Scene &scene)
    {
        if (!scene.HasCutawaySubjects())
        {
            m_subjectDepth = nullptr;
            return;
        }

        if (m_subjectDepth)
            return;

        if (!m_subjects.singleSided)
        {
            RebuildSubjectPipelines();
            UpdateDescriptorSets();
        }

        m_subjectDepth = RequireActiveSceneRendererHost().CreateDepthStencilTarget(
            "cutawaySubjects", RHII.GetDepthFormat(), PE_IMAGE_USAGE_NONE, true, m_depthStencil->GetClearColor().x);
    }

    void BindSubjectDepth(Descriptor &set)
    {
        if (!set.HasBinding(13))
            return;

        Image *image = GetGlobalComponent<DepthPass>()->GetSubjectDepth();
        if (!image)
            image = ModelAsset::GetDefaultResources().black;

        set.SetImageView(13, image->GetSRV());
    }

    void DepthPass::Init()
    {
        SceneRendererHost &host = RequireActiveSceneRendererHost();
        m_subjectDepth = nullptr;
        m_depthStencil = host.GetDepthStencilTarget("depthStencil");
        m_visibility = SceneUsesVisibilityBuffer() ? host.GetRenderTarget("visibility") : nullptr;

        m_attachments.clear();
        if (m_visibility)
        {
            Attachment visibility{};
            visibility.image = m_visibility;
            visibility.loadOp = PE_LOAD_OP_CLEAR;
            visibility.storeOp = PE_STORE_OP_STORE;
            m_attachments.push_back(visibility);
        }

        Attachment depth{};
        depth.image = m_depthStencil;
        depth.loadOp = PE_LOAD_OP_CLEAR;
        depth.storeOp = PE_STORE_OP_STORE;
        m_attachments.push_back(depth);

        m_raster.Init(m_passInfo);
    }

    void DepthPass::UpdatePassInfo()
    {
        m_raster.Rebuild("DepthPass", m_visibility != nullptr, SceneUsesOpenPBR());

        if (m_subjects.singleSided) // created by the first cutaway subject
            RebuildSubjectPipelines();

        m_masks.Rebuild();
    }

    void DepthPass::RebuildSubjectPipelines()
    {
        ConfigureDepthPipelines(m_subjects,
                                "SubjectDepth",
                                {.visibility = m_visibility != nullptr, .openpbr = SceneUsesOpenPBR(), .subject = true});
    }

    MeshDrawSet DepthPass::GetDrawSet()
    {
        // Under occlusion culling DepthLatePass adds the meshes that came into view this frame.
        return Settings::Get<SceneSettings>().occlusion_culling ? MeshDrawSet::VisibleLastFrame : MeshDrawSet::Frustum;
    }

    void DepthPass::Update()
    {
        Scene &scene = *GetActiveScene();
        m_masks.Update(scene);
        m_raster.UpdateDescriptors(scene, GetMeshDrawLists(scene, GetDrawSet()), m_subjects);
    }

    void DepthPass::CreateUniforms(CommandBuffer *cmd)
    {
        // depth uniforms are created with the geometry
    }

    void DepthPass::UpdateDescriptorSets()
    {
        m_raster.InvalidateDescriptors();
    }

    void DepthPass::DeclareInputs(RGBuilder &builder)
    {
        Scene *scene = GetActiveScene();
        if (!scene)
            return;

        builder.ReadBuffer(scene->GetOpenPBRSkinningBuffer(RHII.GetFrameIndex()));
        builder.ReadBuffer(GetMeshDrawLists(*scene, GetDrawSet()).counters);
    }

    void DepthPass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");

        if (m_scene->GetMeshCount() == 0)
        {
            ClearDepthStencil(cmd);

            if (m_visibility) // the resolve must never read last frame's IDs
                cmd->ClearColors({m_visibility});

            m_scene = nullptr;
            return;
        }

        const PushConstants_DepthPass constants = MakeDepthPassConstants(*m_scene, *m_depthStencil);
        const MeshDrawLists lists = GetMeshDrawLists(*m_scene, GetDrawSet());

        m_masks.Prepare(cmd, *m_scene);

        if (m_subjectDepth)
            DrawSubjectDepth(cmd, constants, lists);

        cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), "DepthPass");
        m_raster.Draw(cmd, *m_scene, *m_depthStencil, constants, lists, m_masks, m_scene->m_useClusterMeshShaders);
        cmd->EndPass();

        m_raster.RasterSmallClusters(cmd, *m_scene, m_depthStencil, m_visibility, lists, false);
        m_scene = nullptr;
    }

    // Replays the visible LODs, instance IDs, pose and alpha coverage of the main draw; only the subject vertex variant
    // clips non-subjects. Cleared every frame, including frames with empty draw lists.
    void DepthPass::DrawSubjectDepth(CommandBuffer *cmd,
                                     const PushConstants_DepthPass &constants,
                                     const MeshDrawLists &lists)
    {
        Attachment depth{};
        depth.image = m_subjectDepth;
        depth.loadOp = PE_LOAD_OP_CLEAR;
        depth.storeOp = PE_STORE_OP_STORE;

        cmd->BeginPass(1, &depth, "SubjectDepth");
        cmd->SetViewport(0.f, 0.f, m_subjectDepth->GetWidth_f(), m_subjectDepth->GetHeight_f());
        cmd->SetScissor(0, 0, m_subjectDepth->GetWidth(), m_subjectDepth->GetHeight());

        for (const SidedDrawLists &side : lists.sides)
        {
            BindDepthGeometry(cmd, m_subjects.For(side.doubleSided), *m_scene, constants);
            DrawMeshLists(cmd, *m_scene, lists, side);
        }

        for (const SidedDrawLists &side : lists.sides)
        {
            m_masks.Draw(cmd,
                         *m_scene,
                         side.alphaCut,
                         lists.counters,
                         side.alphaCutBucket,
                         m_scene->GetMeshIndirectCapacity(),
                         side.doubleSided,
                         nullptr,
                         0,
                         nullptr,
                         true);
        }

        cmd->EndPass();

        cmd->ImageBarrier({.image = m_subjectDepth,
                           .layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           .stageFlags = PE_STAGE_FRAGMENT_SHADER,
                           .accessMask = PE_ACCESS_SHADER_READ});
    }

    void DepthPass::Resize(uint32_t width, uint32_t height)
    {
        Init();

        // Depth-only passes need an explicit rebuild when visibility changes the shaders and color formats.
        if (!m_raster.IsBuiltFor(m_visibility != nullptr, SceneUsesOpenPBR()))
        {
            for (PassInfo *info : GetPassInfos())
                info->DestroyShaders();

            UpdatePassInfo();
        }

        UpdateDescriptorSets();
    }

    void DepthPass::ClearDepthStencil(CommandBuffer *cmd)
    {
        cmd->ClearDepthStencils({m_depthStencil});
    }

    void DepthPass::Destroy()
    {
        m_masks.Clear();
        m_subjects.Retire();
        m_raster.Destroy();
    }

    std::vector<PassInfo *> DepthPass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> passInfos;
        m_raster.AppendTo(passInfos);
        m_subjects.AppendTo(passInfos);
        m_masks.AppendPassInfos(passInfos);
        return passInfos;
    }
} // namespace pe
