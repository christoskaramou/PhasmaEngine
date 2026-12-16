#include "QuerySet.h"
#include "QueryCommands.h"
#include "Device.h"
#include "Utils.h"
#include "API/QueryPool.h"

namespace
{
    void ReleaseVulkanContinuationPools(WGPUQuerySetImpl *qs)
    {
        if (!qs || qs->vulkanContinuationPools.empty())
            return;

        std::vector<pe::QueryPool *> pools;
        for (auto &[idx, list] : qs->vulkanContinuationPools)
        {
            (void)idx;
            for (pe::QueryPool *pool : list)
            {
                if (pool)
                    pools.push_back(pool);
            }
        }

        qs->vulkanContinuationPools.clear();

        if (pools.empty() || !qs->device || !qs->device->rhi)
            return;

        pwgpu::DeferDestroy(qs->device, [pools = std::move(pools)]() mutable
                            {
                                for (pe::QueryPool *&pool : pools)
                                    pe::QueryPool::Destroy(pool); });
    }
} // namespace

extern "C"
{

    void wgpuQuerySetAddRef(WGPUQuerySet qs)
    {
        if (qs)
            qs->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuQuerySetRelease(WGPUQuerySet qs)
    {
        if (!qs)
            return;
        if (qs->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            ReleaseVulkanContinuationPools(qs);
            if (qs->backendQueryPool != 0 && qs->device && qs->device->rhi)
            {
                pe::QueryPool *pool = qs->backendQueryPool;
                qs->backendQueryPool = nullptr;
                qs->device->DeferDestroy([pool]() mutable
                                         { pe::QueryPool::Destroy(pool); });
            }
            if (qs->device)
                pwgpu::ReleaseDevice(qs->device);
            delete qs;
        }
    }

    void wgpuQuerySetDestroy(WGPUQuerySet qs)
    {
        if (!qs || qs->destroyed)
            return;
        qs->destroyed = true;
        ReleaseVulkanContinuationPools(qs);
    }

    uint32_t wgpuQuerySetGetCount(WGPUQuerySet qs)
    {
        return qs ? qs->count : 0;
    }

    WGPUQueryType wgpuQuerySetGetType(WGPUQuerySet qs)
    {
        return qs ? qs->type : WGPUQueryType_Occlusion;
    }

    void wgpuQuerySetSetLabel(WGPUQuerySet qs, WGPUStringView label)
    {
        if (qs)
            qs->label = pwgpu::ToString(label);
    }

} // extern "C"
