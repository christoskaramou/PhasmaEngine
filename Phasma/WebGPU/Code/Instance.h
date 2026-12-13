#pragma once

#include <cstring>
#include <string>
#include <vector>
#include <webgpu/webgpu.h>
#include "FutureRegistry.h"

namespace pe
{
    class RHI;
}

struct WGPUInstanceImpl
{
    std::atomic<uint32_t> refCount{1};
    std::string label;
    pwgpu::FutureRegistry futures;

    pe::RHI *rhi = nullptr;
    bool ownsRhi = false;
};

namespace pwgpu
{
    inline WGPUStringView AllocOwnedStringView(const std::string &s)
    {
        if (s.empty())
            return {nullptr, 0};

        char *buf = new char[s.size() + 1];
        std::memcpy(buf, s.data(), s.size());
        buf[s.size()] = '\0';
        return {buf, s.size()};
    }

    inline void FillOwnedFeatures(const std::vector<WGPUFeatureName> &src,
                                  WGPUSupportedFeatures *out)
    {
        if (src.empty())
        {
            out->featureCount = 0;
            out->features = nullptr;
            return;
        }

        auto *arr = new WGPUFeatureName[src.size()];
        std::memcpy(arr, src.data(), src.size() * sizeof(WGPUFeatureName));
        out->featureCount = src.size();
        out->features = arr;
    }
} // namespace pwgpu
