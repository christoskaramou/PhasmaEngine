#include "Render/ScriptRenderPasses.h"

namespace pe
{
    namespace
    {
        std::vector<ScriptRenderPass> s_scriptRenderPasses;
        uint64_t s_scriptRenderPassesRevision = 0;
        const void *s_luaRenderPassOwner = nullptr;
    } // namespace

    void SetLuaRenderPassOwner(const void *owner)
    {
        s_luaRenderPassOwner = owner;
    }

    const void *GetLuaRenderPassOwner()
    {
        return s_luaRenderPassOwner;
    }

    void RegisterScriptRenderPass(const std::string &name, uint32_t order, std::function<void(CommandBuffer *)> execute,
                                  const void *owner, std::vector<std::string> reads, std::vector<std::string> writes)
    {
        auto callback = std::make_shared<decltype(execute)>(std::move(execute));
        for (auto &pass : s_scriptRenderPasses)
        {
            if (pass.name == name)
            {
                pass.order = order;
                pass.execute = std::move(callback);
                pass.owner = owner;
                pass.reads = std::move(reads);
                pass.writes = std::move(writes);
                s_scriptRenderPassesRevision++;
                return;
            }
        }
        s_scriptRenderPasses.push_back({name, order, std::move(callback), owner, std::move(reads), std::move(writes)});
        s_scriptRenderPassesRevision++;
    }

    void UnregisterScriptRenderPass(const std::string &name)
    {
        auto it = std::remove_if(s_scriptRenderPasses.begin(), s_scriptRenderPasses.end(),
                                 [&name](const ScriptRenderPass &pass)
                                 { return pass.name == name; });
        if (it == s_scriptRenderPasses.end())
            return;
        s_scriptRenderPasses.erase(it, s_scriptRenderPasses.end());
        s_scriptRenderPassesRevision++;
    }

    void ClearScriptRenderPasses(const void *owner)
    {
        const auto it = std::remove_if(s_scriptRenderPasses.begin(), s_scriptRenderPasses.end(),
                                       [owner](const ScriptRenderPass &pass)
                                       { return pass.owner == owner; });
        if (it == s_scriptRenderPasses.end())
            return;
        s_scriptRenderPasses.erase(it, s_scriptRenderPasses.end());
        s_scriptRenderPassesRevision++;
    }

    const std::vector<ScriptRenderPass> &GetScriptRenderPasses()
    {
        return s_scriptRenderPasses;
    }

    const ScriptRenderPass *FindScriptRenderPass(const std::string &name)
    {
        for (const auto &pass : s_scriptRenderPasses)
        {
            if (pass.name == name)
                return &pass;
        }
        return nullptr;
    }

    uint64_t GetScriptRenderPassesRevision()
    {
        return s_scriptRenderPassesRevision;
    }
} // namespace pe
