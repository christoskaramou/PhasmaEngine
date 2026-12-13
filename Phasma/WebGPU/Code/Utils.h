#pragma once

#include <cstring>
#include <webgpu/webgpu.h>
#include "API/RHITypes.h"

struct WGPUDeviceImpl;

namespace pe
{
    class CommandBuffer;
}

namespace pwgpu
{
    // PhasmaCore queues Vulkan barriers until its next GPU-work command flushes them;
    // direct vk calls (beginRendering, dispatch, copies, clears) bypass that and must
    // flush first or the barriers land after the work they guard.
    void FlushPendingBarriers(pe::CommandBuffer *cmd);

    inline std::string ToString(WGPUStringView sv)
    {
        if (!sv.data)
            return {};
        if (sv.length == WGPU_STRLEN)
            return std::string(sv.data);
        return std::string(sv.data, sv.length);
    }

    inline WGPUStringView ToStringView(const char *str)
    {
        if (!str)
            return {nullptr, 0};
        return {str, std::strlen(str)};
    }

    inline WGPUStringView ToStringView(const std::string &s)
    {
        return {s.data(), s.size()};
    }

    inline PeIndexType ToPeIndexType(WGPUIndexFormat format)
    {
        switch (format)
        {
        case WGPUIndexFormat_Uint16:
            return PE_INDEX_TYPE_UINT16;
        case WGPUIndexFormat_Uint32:
            return PE_INDEX_TYPE_UINT32;
        default:
            return PE_INDEX_TYPE_UINT32;
        }
    }

    template <typename T>
    inline const T *FindChained(const WGPUChainedStruct *chain, WGPUSType sType)
    {
        while (chain)
        {
            if (chain->sType == sType)
                return reinterpret_cast<const T *>(chain);
            chain = chain->next;
        }
        return nullptr;
    }

    template <typename T>
    inline T *FindChained(WGPUChainedStruct *chain, WGPUSType sType)
    {
        while (chain)
        {
            if (chain->sType == sType)
                return reinterpret_cast<T *>(chain);
            chain = chain->next;
        }
        return nullptr;
    }

    // Validates a descriptor's chained-struct list against an allow-list of sTypes.
    // For each node whose sType is not in `allowed`, emits a Validation error on
    // `device` and returns false. Null chains are valid. Returns true only if every
    // node in the chain carries an allowed sType. `callsite` is included in the
    // diagnostic to identify the entry point (e.g. "wgpuDeviceCreateShaderModule").
    // `structName` names the descriptor/struct being validated
    // (e.g. "WGPUShaderModuleDescriptor"); may be null to omit.
    bool ValidateChainedStruct(WGPUDeviceImpl *device,
                               const WGPUChainedStruct *chain,
                               std::initializer_list<WGPUSType> allowed,
                               const char *callsite,
                               const char *structName);

} // namespace pwgpu
