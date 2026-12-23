#include "RenderGraph.h"
#include "API/Buffer.h"
#include "API/Command.h"

namespace pe
{
    RGBuilder::RGBuilder()
    {
        m_inputs.reserve(16);
        m_outputs.reserve(8);
    }

    void RGBuilder::Barrier(Image *image,
                            PeImageLayout layout,
                            PeBarrierSync stageFlags,
                            PeBarrierAccess accessMask)
    {
        if (!image)
            return;

        InputInfo info{};
        info.image = image;
        info.layout = layout;
        info.stageFlags = stageFlags;
        info.accessMask = accessMask;
        m_inputs.push_back(info);
    }

    void RGBuilder::Read(Image *image)
    {
        Barrier(image, PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, PE_STAGE_FRAGMENT_SHADER, PE_ACCESS_SHADER_SAMPLED_READ);
    }

    void RGBuilder::ReadCompute(Image *image, bool crossFrameHistory)
    {
        Barrier(image, PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_SAMPLED_READ);

        if (image && crossFrameHistory)
            m_crossFrameInputs.push_back(image);
    }

    void RGBuilder::WriteCompute(Image *image)
    {
        Barrier(image, PE_IMAGE_LAYOUT_GENERAL, PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_STORAGE_WRITE);
    }

    void RGBuilder::ReadRayTracing(Image *image)
    {
        Barrier(image, PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, PE_STAGE_RAY_TRACING_SHADER_KHR, PE_ACCESS_SHADER_SAMPLED_READ);
    }

    void RGBuilder::WriteRayTracing(Image *image)
    {
        // Rays also load their target: hybrid tracing keeps the raster colour already in it.
        Barrier(image, PE_IMAGE_LAYOUT_GENERAL, PE_STAGE_RAY_TRACING_SHADER_KHR,
                PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE);
    }

    void RGBuilder::OutputColor(Image *image, bool loads)
    {
        if (!image)
            return;

        OutputInfo info{};
        info.image = image;
        info.finalLayout = PE_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        info.stageFlags = PE_STAGE_COLOR_ATTACHMENT_OUTPUT;
        info.accessMask = PE_ACCESS_COLOR_ATTACHMENT_WRITE;
        info.loads = loads;
        m_outputs.push_back(info);
    }

    void RGBuilder::OutputDepth(Image *image, bool loads)
    {
        if (!image)
            return;

        OutputInfo info{};
        info.image = image;
        info.finalLayout = PE_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        info.stageFlags = PE_STAGE_EARLY_FRAGMENT_TESTS | PE_STAGE_LATE_FRAGMENT_TESTS;
        info.accessMask = PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE;
        info.loads = loads;
        m_outputs.push_back(info);
    }

    void RGBuilder::OutputCustom(Image *image, PeImageLayout layout, PeBarrierSync stage, PeBarrierAccess access)
    {
        if (!image)
            return;

        OutputInfo info{};
        info.image = image;
        info.finalLayout = layout;
        info.stageFlags = stage;
        info.accessMask = access;
        m_outputs.push_back(info);
    }

    void RGBuilder::ReadBuffer(Buffer *buffer)
    {
        if (buffer)
            m_bufferReads.push_back(buffer);
    }

    void RGBuilder::WriteBuffer(Buffer *buffer)
    {
        if (buffer)
            m_bufferWrites.push_back(buffer);
    }

    void RGBuilder::Reset()
    {
        m_inputs.clear();
        m_crossFrameInputs.clear();
        m_outputs.clear();
        m_bufferReads.clear();
        m_bufferWrites.clear();
    }

    void RenderGraph::AddPass(PassID id, uint32_t order, std::string name, std::function<bool()> condition, IRenderPassComponent *component)
    {
        AddUniquePass({id, order, std::move(name), std::move(condition), component, nullptr, nullptr});
    }

    void RenderGraph::AddPass(PassID id, uint32_t order, std::string name, std::function<bool()> condition, PassCallback callback,
                              std::function<void(RGBuilder &)> declare)
    {
        AddUniquePass({id, order, std::move(name), std::move(condition), nullptr, std::move(callback), std::move(declare)});
    }

    void RenderGraph::AddUniquePass(Pass pass)
    {
        const bool duplicate = std::any_of(m_passes.begin(), m_passes.end(), [&](const Pass &other)
                                           { return other.id == pass.id; });
        PE_ERROR_IF(duplicate, "RenderGraph::AddPass duplicate pass id: %u", static_cast<unsigned>(pass.id));
        m_passes.push_back(std::move(pass));
    }

    void RenderGraph::Compile(bool logProblems)
    {
        std::sort(m_passes.begin(), m_passes.end(),
                  [](const Pass &a, const Pass &b)
                  { return a.order != b.order ? a.order < b.order : a.id < b.id; });

        std::vector<PassIO> passIO;
        passIO.reserve(m_passes.size());
        for (const Pass &pass : m_passes)
            passIO.push_back(CollectIO(pass));

        m_problems.clear();
        CheckReads(passIO);
        CheckFeedbackLoops(passIO);
        CheckColumns(passIO);
        CheckUndeclaredPasses();

        if (!logProblems)
            return;

        for (const Problem &problem : m_problems)
            PE_WARN("[RenderGraph] %s", problem.text.c_str());
    }

    namespace
    {
        template <class T>
        bool Contains(const std::vector<T> &items, const T &item)
        {
            return std::find(items.begin(), items.end(), item) != items.end();
        }

        template <class T>
        void AddUnique(std::vector<T> &items, const T &item)
        {
            if (!Contains(items, item))
                items.push_back(item);
        }
    } // namespace

    // What a pass touches this frame; empty when it is off or declares nothing.
    RenderGraph::PassIO RenderGraph::CollectIO(const Pass &pass)
    {
        PassIO io;
        if ((!pass.component && !pass.declare) || !pass.condition())
            return io;

        m_builderScratch.Reset();
        if (pass.component)
        {
            pass.component->DeclareInputs(m_builderScratch);
            pass.component->DeclareOutputs(m_builderScratch);
        }
        else
        {
            pass.declare(m_builderScratch);
        }

        for (const InputInfo &input : m_builderScratch.m_inputs)
        {
            const Resource image{input.image, &input.image->GetName(), "image"};
            AddUnique(IsReadOnlyAccess(input.accessMask) ? io.reads : io.writes, image);
            if (input.layout == PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                AddUnique(io.sampled, image);
        }

        for (Image *image : m_builderScratch.m_crossFrameInputs)
            AddUnique(io.history, {image, &image->GetName(), "image"});

        for (const OutputInfo &output : m_builderScratch.m_outputs)
        {
            const Resource image{output.image, &output.image->GetName(), "image"};
            AddUnique(io.writes, image);
            if (output.finalLayout == PE_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL)
                AddUnique(io.attachments, image);
            if (output.loads)
                AddUnique(io.loads, image);
        }

        for (Buffer *buffer : m_builderScratch.m_bufferReads)
            AddUnique(io.reads, {buffer, &buffer->GetName(), "buffer"});
        for (Buffer *buffer : m_builderScratch.m_bufferWrites)
            AddUnique(io.writes, {buffer, &buffer->GetName(), "buffer"});

        return io;
    }

    const RenderGraph::Pass *RenderGraph::WriterBefore(const std::vector<PassIO> &passIO, size_t index, const Resource &resource) const
    {
        while (index-- > 0)
        {
            if (Contains(passIO[index].writes, resource))
                return &m_passes[index];
        }

        return nullptr;
    }

    const RenderGraph::Pass *RenderGraph::WriterAfter(const std::vector<PassIO> &passIO, size_t index, const Resource &resource) const
    {
        while (++index < passIO.size())
        {
            if (Contains(passIO[index].writes, resource))
                return &m_passes[index];
        }

        return nullptr;
    }

    void RenderGraph::AddProblem(const Pass &pass, const void *resource, std::string text)
    {
        m_problems.push_back({pass.id, resource, pass.name + ' ' + std::move(text)});
    }

    void RenderGraph::CheckReads(const std::vector<PassIO> &passIO)
    {
        for (size_t i = 0; i < m_passes.size(); ++i)
        {
            const Pass &pass = m_passes[i];
            const PassIO &io = passIO[i];
            for (const Resource &read : io.reads)
            {
                const Pass *before = WriterBefore(passIO, i, read);
                const Pass *after = WriterAfter(passIO, i, read);
                const std::string name = std::string(read.kind) + " '" + *read.name + "'";
                const bool history = Contains(io.history, read);
                if (before)
                {
                    if (history)
                        AddProblem(pass, read.handle, "reads cross-frame history " + name + " after " + before->name + " overwrites it");
                }
                else if (Contains(io.writes, read))
                {
                    // Its own last-frame output (TAA, GI history), which is wrong only if a later pass writes it too.
                    if (after)
                        AddProblem(pass, read.handle, "reads " + name + " before " + after->name + " writes it");
                }
                else if (!history || !after)
                {
                    AddProblem(pass, read.handle, "reads " + name + " before any pass writes it");
                }
            }

            // A loaded attachment keeps what an earlier pass wrote: ordering only, no barrier. With no
            // earlier writer it holds last frame's contents, which is wrong only if a later pass writes it.
            for (const Resource &load : io.loads)
            {
                const Pass *after = WriterAfter(passIO, i, load);
                if (after && !WriterBefore(passIO, i, load))
                    AddProblem(pass, load.handle, "loads image '" + *load.name + "' before " + after->name + " writes it");
            }
        }
    }

    void RenderGraph::CheckFeedbackLoops(const std::vector<PassIO> &passIO)
    {
        for (size_t i = 0; i < m_passes.size(); ++i)
        {
            for (const Resource &target : passIO[i].attachments)
            {
                if (Contains(passIO[i].sampled, target))
                    AddProblem(m_passes[i], target.handle, "samples image '" + *target.name + "' while rendering into it");
            }
        }
    }

    void RenderGraph::CheckColumns(const std::vector<PassIO> &passIO)
    {
        const auto checkPair = [&](size_t first, size_t second)
        {
            const PassIO &a = passIO[first];
            const PassIO &b = passIO[second];
            const auto uses = [](const PassIO &io, const Resource &resource)
            {
                return Contains(io.reads, resource) || Contains(io.loads, resource) || Contains(io.writes, resource);
            };
            const auto report = [&](const Resource &resource)
            {
                AddProblem(m_passes[second],
                           resource.handle,
                           "and " + m_passes[first].name + " share '" + *resource.name + "' in one column, and one of them writes it");
            };

            for (const Resource &written : b.writes)
            {
                if (uses(a, written))
                    report(written);
            }

            for (const Resource &written : a.writes)
            {
                if (uses(b, written) && !Contains(b.writes, written))
                    report(written);
            }
        };

        for (size_t second = 1; second < m_passes.size(); ++second)
        {
            for (size_t first = second; first-- > 0 && m_passes[first].order == m_passes[second].order;)
                checkPair(first, second);
        }
    }

    // A script (callback) pass that declares nothing records whatever it touches out of the graph's sight, so it runs alone.
    void RenderGraph::CheckUndeclaredPasses()
    {
        for (const Pass &script : m_passes)
        {
            if (!script.callback || script.declare || !script.condition())
                continue;

            const auto other = std::find_if(m_passes.begin(), m_passes.end(), [&](const Pass &pass)
                                            { return pass.id != script.id && pass.order == script.order && pass.condition(); });
            if (other != m_passes.end())
                AddProblem(script, nullptr, "shares a column with " + other->name + "; script passes run alone");
        }
    }

    void RenderGraph::ExecuteSinglePass(CommandBuffer *cmd, Pass &pass, RGBuilder &builder, bool issueInputBarriers)
    {
        if (!pass.condition())
            return;

        // RAII scopes: both our profiler and Tracy end automatically on early returns
        CpuProfileScope peScope(pass.profileName);
#ifdef PE_TRACY
        ZoneScoped;
        ZoneName(pass.name.c_str(), pass.name.size());
#endif

        if (pass.callback)
        {
            if (pass.declare && issueInputBarriers)
            {
                builder.Reset();
                pass.declare(builder);
                if (!builder.m_inputs.empty())
                    cmd->ImageBarriers(builder.m_inputs);
            }
            PE_PROFILE_COUNTER("RG Callback Passes", 1);
            PE_PROFILE_SCOPE("RG Callback");
            pass.callback(cmd);
            return;
        }

        if (!pass.component)
            return;

        {
            PE_PROFILE_SCOPE("RG Builder Reset");
            builder.Reset();
        }
        if (issueInputBarriers)
        {
            PE_PROFILE_SCOPE("RG DeclareInputs");
            pass.component->DeclareInputs(builder);
        }
        {
            PE_PROFILE_SCOPE("RG DeclareOutputs");
            pass.component->DeclareOutputs(builder);
        }
        PE_PROFILE_COUNTER("RG Component Passes", 1);
        PE_PROFILE_COUNTER("RG Input Image Count", builder.m_inputs.size());
        PE_PROFILE_COUNTER("RG Output Image Count", builder.m_outputs.size());

        if (!builder.m_inputs.empty())
        {
            PE_PROFILE_SCOPE("RG Input ImageBarriers");
            cmd->ImageBarriers(builder.m_inputs);
        }

        {
            PE_PROFILE_SCOPE("RG ExecutePass");
            pass.component->ExecutePass(cmd);
        }

        // Apply tracked-state fixup for custom outputs (non-attachment).
        // Attachment barriers and tracking are handled by BeginPass/EndPass.
        {
            PE_PROFILE_SCOPE("RG Output Fixup");
            for (auto &output : builder.m_outputs)
            {
                if (!output.image || output.finalLayout == PE_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL)
                    continue;

                ImageTrackInfo fixup{};
                fixup.image = output.image;
                fixup.layout = output.finalLayout;
                fixup.stageFlags = output.stageFlags;
                fixup.accessMask = output.accessMask;
                output.image->SetCurrentInfoAll(fixup);
            }
        }
    }

    void RenderGraph::AddColumnBarrier(const InputInfo &input)
    {
        const auto same = std::find_if(m_columnBarriers.begin(), m_columnBarriers.end(), [&](const InputInfo &other)
                                       { return other.image == input.image &&
                                                other.layout == input.layout &&
                                                other.baseArrayLayer == input.baseArrayLayer &&
                                                other.arrayLayers == input.arrayLayers &&
                                                other.baseMipLevel == input.baseMipLevel &&
                                                other.mipLevels == input.mipLevels; });
        if (same == m_columnBarriers.end())
        {
            m_columnBarriers.push_back(input);
            return;
        }

        same->stageFlags = same->stageFlags | input.stageFlags;
        same->accessMask = same->accessMask | input.accessMask;
    }

    void RenderGraph::ExecuteColumn(CommandBuffer *cmd, size_t begin, size_t end)
    {
        // The column's passes do not depend on each other (Compile reports any that do), so one barrier
        // batch covers all their inputs and the GPU can overlap them.
        m_columnBarriers.clear();
        for (size_t i = begin; i < end; ++i)
        {
            const Pass &pass = m_passes[i];
            if ((!pass.component && !pass.declare) || !pass.condition())
                continue;

            m_builderScratch.Reset();
            if (pass.component)
                pass.component->DeclareInputs(m_builderScratch);
            else
                pass.declare(m_builderScratch);

            for (const InputInfo &input : m_builderScratch.m_inputs)
                AddColumnBarrier(input);
        }

        if (!m_columnBarriers.empty())
        {
            PE_PROFILE_SCOPE("RG Column ImageBarriers");
            cmd->ImageBarriers(m_columnBarriers);
        }

        for (size_t i = begin; i < end; ++i)
            ExecuteSinglePass(cmd, m_passes[i], m_builderScratch, false);
    }

    void RenderGraph::Execute(CommandBuffer *cmd)
    {
        for (size_t begin = 0; begin < m_passes.size();)
        {
            size_t end = begin + 1;
            while (end < m_passes.size() && m_passes[end].order == m_passes[begin].order)
                ++end;
            if (end - begin == 1)
                ExecuteSinglePass(cmd, m_passes[begin], m_builderScratch);
            else
                ExecuteColumn(cmd, begin, end);
            begin = end;
        }
    }

    void RenderGraph::SetPassOrders(const std::unordered_map<PassID, uint32_t> &orders)
    {
        for (Pass &pass : m_passes)
        {
            if (const auto it = orders.find(pass.id); it != orders.end())
                pass.order = it->second;
        }
    }

    std::vector<RenderGraph::Problem> RenderGraph::NewProblems(const std::unordered_map<PassID, uint32_t> &orders) const
    {
        // Compile both orders fresh: pass conditions may have changed since this graph compiled.
        RenderGraph current;
        RenderGraph moved;
        current.m_passes = m_passes;
        current.Compile(false);
        moved.m_passes = m_passes;
        moved.SetPassOrders(orders);
        moved.Compile(false);

        std::vector<Problem> added;
        for (const Problem &found : moved.m_problems)
        {
            const bool alreadyThere = std::any_of(current.m_problems.begin(), current.m_problems.end(), [&](const Problem &p)
                                                  { return p.pass == found.pass && p.resource == found.resource; });
            if (!alreadyThere)
                added.push_back(found);
        }
        return added;
    }

    void RenderGraph::Clear()
    {
        m_passes.clear();
        m_problems.clear();
    }
} // namespace pe
