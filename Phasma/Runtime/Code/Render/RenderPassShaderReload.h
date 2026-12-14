#pragma once

#include <cstddef>
#include <optional>

namespace pe
{
    class IRenderPassComponent;

    bool ReloadRenderPassShaders(IRenderPassComponent &renderPass, std::optional<size_t> changedShaderHash = std::nullopt);

    size_t ShaderReloadRevision();

    template <class T>
    struct FailedVariant
    {
        std::optional<T> request;
        size_t revision = 0;

        bool Suppress(T requested)
        {
            if (request == requested && revision == ShaderReloadRevision())
                return true;

            request.reset();
            return false;
        }
    };

    // UpdatePassInfo compiles the selected key. Keep it in sync with the shader restored on failure.
    template <class T>
    void SwitchRenderPassVariant(IRenderPassComponent &pass, T &key, T requested, FailedVariant<T> &failed)
    {
        if (failed.Suppress(requested) || key == requested)
            return;

        const T previous = key;
        key = requested;
        if (!ReloadRenderPassShaders(pass))
        {
            key = previous;
            failed = {requested, ShaderReloadRevision()};
        }
    }

    void ReloadRenderPassShaders(const OrderedMap<size_t, IRenderPassComponent *> &renderPassComponents,
                                 std::optional<size_t> changedShaderHash = std::nullopt);
} // namespace pe
