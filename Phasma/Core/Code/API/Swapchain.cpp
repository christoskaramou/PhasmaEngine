#include "API/Swapchain_Internal.h"
#include "API/Image.h"
#include "API/RHI.h"
#if defined(PE_VULKAN)
#include "API/Vulkan/VulkanSwapchainImpl.h"
#endif
#if defined(PE_WIN32)
#include "API/DX12/Dx12SwapchainImpl.h"
#include "SDL_syswm.h"
#endif
#if defined(PE_WEB)
#include "API/WebGPU/WebGpuSwapchainImpl.h"
#endif

namespace pe
{
    Swapchain::Impl *CreateSwapchainImpl(Swapchain *owner, const SwapchainDesc &desc)
    {
        const PeGraphicsApi api = RHII.GetApi();
        switch (api)
        {
#if defined(PE_VULKAN)
        case PE_GRAPHICS_API_VULKAN:
            return new VulkanSwapchainImpl(owner, desc);
#endif
        case PE_GRAPHICS_API_DX12:
#if defined(PE_WIN32)
            return new Dx12SwapchainImpl(owner, desc);
#else
            PE_ERROR("CreateSwapchainImpl: DX12 backend is Windows-only");
            return nullptr;
#endif
#if defined(PE_WEB)
        case PE_GRAPHICS_API_WEBGPU:
            return new WebGpuSwapchainImpl(owner, desc);
#endif
        default:
            PE_ERROR("CreateSwapchainImpl: unsupported graphics api %u", static_cast<uint32_t>(api));
            return nullptr;
        }
    }

    Swapchain *Swapchain::Create(const SwapchainDesc &desc)
    {
        Swapchain *sc = new Swapchain(desc);
#if defined(PE_TRACK_RESOURCES)
        PeTracker::Track(typeid(Swapchain), reinterpret_cast<void *>(sc));
#if !defined(PE_TRACK_RESOURCES_NOSPAM)
        PE_INFO("Object Swapchain created (Handle: %p)", reinterpret_cast<void *>(sc));
#endif
#endif
        return sc;
    }

    void Swapchain::Destroy(Swapchain *&sc)
    {
        if (sc)
        {
#if defined(PE_TRACK_RESOURCES) && !defined(PE_TRACK_RESOURCES_NOSPAM)
            PE_INFO("Object Swapchain destroyed (Handle: %p)", reinterpret_cast<void *>(sc));
#endif
            delete sc;
#if defined(PE_TRACK_RESOURCES)
            PeTracker::Untrack(typeid(Swapchain), reinterpret_cast<void *>(sc));
#endif
            sc = nullptr;
        }
    }

    std::vector<Swapchain *> Swapchain::GetHandles()
    {
#if defined(PE_TRACK_RESOURCES)
        auto ptrs = PeTracker::GetHandles(typeid(Swapchain));
        std::vector<Swapchain *> out;
        out.reserve(ptrs.size());
        for (void *p : ptrs)
            out.push_back(static_cast<Swapchain *>(p));
        return out;
#else
        return {};
#endif
    }

#if defined(PE_WIN32)
    struct Swapchain::DisplayState
    {
        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        HMONITOR monitor = nullptr;
    };

    static HMONITOR WindowMonitor(SDL_Window *window)
    {
        if (!window || !SDL_GetWindowData(window, "pe.hdr"))
            return nullptr;

        SDL_SysWMinfo info{};
        SDL_VERSION(&info.version);
        if (!SDL_GetWindowWMInfo(window, &info))
            return nullptr;

        return MonitorFromWindow(info.info.win.window, MONITOR_DEFAULTTONEAREST);
    }

    static float RequestedHdrPeak(IDXGIFactory1 *factory, HMONITOR monitor)
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf())); ++i)
        {
            ComPtr<IDXGIOutput> output;
            for (UINT j = 0; SUCCEEDED(adapter->EnumOutputs(j, output.ReleaseAndGetAddressOf())); ++j)
            {
                ComPtr<IDXGIOutput6> advanced;
                DXGI_OUTPUT_DESC1 desc{};
                if (FAILED(output.As(&advanced)) || FAILED(advanced->GetDesc1(&desc)) || desc.Monitor != monitor)
                    continue;

                if (desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 && desc.MaxLuminance > 203.f)
                    return std::min(desc.MaxLuminance, 10000.f);

                return 0.f;
            }
        }

        return 0.f;
    }
#endif

    bool Swapchain::DisplayChanged(SDL_Window *window) const
    {
#if defined(PE_WIN32)
        // DXGI invalidates the factory on display reconfiguration, including changes on the same output.
        return m_display && (m_display->monitor != WindowMonitor(window) || !m_display->factory->IsCurrent());
#else
        return false;
#endif
    }

    Swapchain::Swapchain(const SwapchainDesc &desc)
        : m_presentMode{desc.presentMode},
          m_width{desc.width},
          m_height{desc.height},
          m_name{desc.name}
    {
#if defined(PE_WIN32)
        if (auto monitor = WindowMonitor(desc.window))
        {
            auto state = std::make_unique<DisplayState>();
            state->monitor = monitor;
            if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&state->factory))))
            {
                m_hdrPeakNits = RequestedHdrPeak(state->factory.Get(), monitor);
                m_display = std::move(state);
            }
        }
#endif
        m_impl = CreateSwapchainImpl(this, desc);
        PE_ERROR_IF(!m_impl, "Swapchain: backend returned null Impl from CreateSwapchainImpl");
    }

    Swapchain::~Swapchain()
    {
        for (Image *image : m_images)
        {
            if (image)
                Image::Destroy(image);
        }
        m_images.clear();
        delete m_impl;
        m_impl = nullptr;
    }

    uint32_t Swapchain::AquireNextImage(Semaphore *semaphore)
    {
        return m_impl->AquireNextImage(semaphore);
    }

    bool Swapchain::WaitForNextFrame()
    {
        return m_impl->WaitForNextFrame();
    }

    void Swapchain::Present()
    {
        m_impl->Present();
    }
} // namespace pe
