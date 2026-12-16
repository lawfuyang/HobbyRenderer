

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <directx/d3dx12_check_feature_support.h>
#include <nvrhi/d3d12.h>
#include <SDL3/SDL_video.h>  // SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN
#include "../external/nvrhi/src/common/dxgi-format.h"

#include "GraphicRHI.h"
#include "Config.h"

// Opts the process into the D3D12Core.dll staged next to the executable (CMakeLists' AGILITY_SDK_VERSION)
// instead of the system one. Both must agree: the runtime rejects an SDK version it does not implement, and
// shader model 6.9 — the model RayQuery needs for RAYQUERY_FLAG_ALLOW_OPACITY_MICROMAPS — comes with 1.619+.
extern "C" { __declspec(dllexport) extern const UINT D3D12SDKVersion = D3D12_SDK_VERSION; }
extern "C" { __declspec(dllexport) extern const char* D3D12SDKPath = ".\\"; }

using Microsoft::WRL::ComPtr;

IDXGIAdapter1* g_DXGIAdapter = nullptr;

class D3D12GraphicRHI : public GraphicRHI
{
public:
    SDL_Window* m_Window = nullptr;
    ComPtr<IDXGIAdapter1> m_Adapter;
    ComPtr<IDXGIFactory6> m_Factory;
    ComPtr<ID3D12Device> m_Device;
    ComPtr<ID3D12CommandQueue> m_CommandQueue;
    ComPtr<ID3D12CommandQueue> m_CopyQueue;
    ComPtr<IDXGISwapChain3> m_SwapChain;
    // Non-null only while the D3D12 debug layer is active (--rhidebug); drains its stored messages
    // into SDL_Log so API warnings and errors end up in output.txt with the rest of the log.
    ComPtr<ID3D12InfoQueue> m_InfoQueue;
    bool m_bTearingSupported = false;
    bool m_bTightAlignmentSupported = false;
    bool m_bDisplaySupportsHDR = false;
    int m_MicroProfileGfxQueue = -1;

    ~D3D12GraphicRHI() override { Shutdown(); }

    void* CreateNativeD3D12Fence(uint64_t initialValue) override
    {
        ComPtr<ID3D12Fence> fence;
        const HRESULT hr = m_Device->CreateFence(initialValue, D3D12_FENCE_FLAG_NONE,
                                                 IID_PPV_ARGS(fence.GetAddressOf()));
        if (FAILED(hr))
        {
            SDL_Log("[D3D12RHI] CreateFence failed: 0x%08X", static_cast<uint32_t>(hr));
            return nullptr;
        }
        return fence.Detach();
    }

    void QueueSignalNativeFence(void* nativeFence, uint64_t value) override
    {
        SDL_assert(nativeFence != nullptr);
        if (!nativeFence)
            return;
        const HRESULT hr = m_CommandQueue->Signal(static_cast<ID3D12Fence*>(nativeFence), value);
        if (FAILED(hr))
            SDL_LOG_ASSERT_FAIL("ID3D12CommandQueue::Signal failed", "[D3D12RHI] Queue Signal failed: 0x%08X",
                                static_cast<uint32_t>(hr));
    }

    void QueueWaitNativeFence(void* nativeFence, uint64_t value) override
    {
        SDL_assert(nativeFence != nullptr);
        if (!nativeFence)
            return;
        const HRESULT hr = m_CommandQueue->Wait(static_cast<ID3D12Fence*>(nativeFence), value);
        if (FAILED(hr))
            SDL_LOG_ASSERT_FAIL("ID3D12CommandQueue::Wait failed", "[D3D12RHI] Queue Wait failed: 0x%08X",
                                static_cast<uint32_t>(hr));
    }

    bool GetTextureCopyableFootprints(const nvrhi::TextureDesc& desc,
        uint32_t firstSubresource, uint32_t numSubresources,
        std::vector<TextureCopyFootprint>& outFootprints, uint64_t& outTotalBytes) override
    {
        SDL_assert(m_Device != nullptr);
        if (!m_Device || numSubresources == 0 || desc.format == nvrhi::Format::UNKNOWN)
            return false;

        D3D12_RESOURCE_DESC resourceDesc{};
        switch (desc.dimension)
        {
        case nvrhi::TextureDimension::Texture1D:
        case nvrhi::TextureDimension::Texture1DArray:
            resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
            resourceDesc.DepthOrArraySize = static_cast<UINT16>(desc.arraySize);
            break;
        case nvrhi::TextureDimension::Texture3D:
            resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
            resourceDesc.DepthOrArraySize = static_cast<UINT16>(desc.depth);
            break;
        case nvrhi::TextureDimension::Texture2D:
        case nvrhi::TextureDimension::Texture2DArray:
        case nvrhi::TextureDimension::TextureCube:
        case nvrhi::TextureDimension::TextureCubeArray:
            resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            resourceDesc.DepthOrArraySize = static_cast<UINT16>(desc.arraySize);
            break;
        default:
            return false;
        }

        const nvrhi::DxgiFormatMapping& formatMapping = nvrhi::getDxgiFormatMapping(desc.format);
        // Copyable footprints need the concrete typed resource format, matching the descriptor nvrhi
        // creates for the texture; the typeless resourceFormat is rejected by GetCopyableFootprints.
        const DXGI_FORMAT resourceFormat = formatMapping.rtvFormat != DXGI_FORMAT_UNKNOWN
            ? formatMapping.rtvFormat : formatMapping.resourceFormat;
        if (resourceFormat == DXGI_FORMAT_UNKNOWN)
            return false;

        resourceDesc.Width = desc.width;
        resourceDesc.Height = desc.dimension == nvrhi::TextureDimension::Texture1D ||
            desc.dimension == nvrhi::TextureDimension::Texture1DArray ? 1 : desc.height;
        resourceDesc.MipLevels = static_cast<UINT16>(desc.mipLevels);
        resourceDesc.Format = resourceFormat;
        resourceDesc.SampleDesc.Count = 1;
        resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(numSubresources);
        std::vector<UINT> numRows(numSubresources);
        std::vector<UINT64> rowSizes(numSubresources);
        UINT64 totalBytes = 0;
        m_Device->GetCopyableFootprints(&resourceDesc, firstSubresource, numSubresources, 0,
            layouts.data(), numRows.data(), rowSizes.data(), &totalBytes);

        outFootprints.resize(numSubresources);
        for (uint32_t i = 0; i < numSubresources; ++i)
        {
            TextureCopyFootprint& out = outFootprints[i];
            out.m_Offset = layouts[i].Offset;
            out.m_RowSize = rowSizes[i];
            out.m_RowPitch = layouts[i].Footprint.RowPitch;
            out.m_NumRows = numRows[i];
            out.m_Width = layouts[i].Footprint.Width;
            out.m_Height = layouts[i].Footprint.Height;
            out.m_Depth = layouts[i].Footprint.Depth;
        }
        outTotalBytes = totalBytes;
        return true;
    }

    void Initialize(SDL_Window* window) override
    {
        m_Window = window;

        if (Config::Get().m_EnableValidation)
        {
            // D3D12GetInterface rather than the legacy D3D12GetDebugInterface: the latter resolves against the
            // system runtime, which raises 0x87A once the process has opted into an Agility D3D12Core.
            ComPtr<ID3D12Debug> debugController;
            const HRESULT hr = D3D12GetInterface(CLSID_D3D12Debug, IID_PPV_ARGS(&debugController));
            if (SUCCEEDED(hr))
            {
                debugController->EnableDebugLayer();

                if (Config::Get().m_EnableGPUAssistedValidation)
                {
                    ComPtr<ID3D12Debug1> debugController1;
                    if (SUCCEEDED(debugController->QueryInterface(IID_PPV_ARGS(&debugController1))))
                    {
                        debugController1->SetEnableGPUBasedValidation(TRUE);
                    }
                    else
                    {
                        SDL_LOG_ASSERT_FAIL("debugController->QueryInterface(ID3D12Debug1) failed", "debugController->QueryInterface(ID3D12Debug1) failed: 0x%08X", hr);
                    }
                }
            }
            else
            {
                SDL_LOG_ASSERT_FAIL("D3D12GetInterface(CLSID_D3D12Debug) failed", "D3D12GetInterface(CLSID_D3D12Debug) failed: 0x%08X", hr);
            }
        }

        HRESULT hr = CreateDXGIFactory2(Config::Get().m_EnableValidation ? DXGI_CREATE_FACTORY_DEBUG : 0, IID_PPV_ARGS(&m_Factory));
        if (FAILED(hr))
        {
            SDL_LOG_ASSERT_FAIL("CreateDXGIFactory2 failed", "CreateDXGIFactory2 failed: 0x%08X", hr);
            return;
        }

        for (UINT adapterIndex = 0; DXGI_ERROR_NOT_FOUND != m_Factory->EnumAdapters1(adapterIndex, &m_Adapter); ++adapterIndex)
        {
            DXGI_ADAPTER_DESC1 desc;
            m_Adapter->GetDesc1(&desc);

            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;

            if (SUCCEEDED(D3D12CreateDevice(m_Adapter.Get(), D3D_FEATURE_LEVEL_11_0, _uuidof(ID3D12Device), nullptr)))
            {
                break;
            }
        }

        if (m_Adapter == nullptr)
        {
            SDL_LOG_ASSERT_FAIL("No suitable DXGI adapter found", "No suitable DXGI adapter found");
            return;
        }

        g_DXGIAdapter = m_Adapter.Get();

        // Try creating with a baseline level first to get a device to query features from
        hr = D3D12CreateDevice(m_Adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_Device));
        if (FAILED(hr))
        {
            SDL_LOG_ASSERT_FAIL("D3D12CreateDevice failed", "D3D12CreateDevice (baseline) failed: 0x%08X", hr);
            return;
        }

        CD3DX12FeatureSupport featureSupport;
        hr = featureSupport.Init(m_Device.Get());
        if (SUCCEEDED(hr))
        {
            D3D_FEATURE_LEVEL maxLevel = featureSupport.MaxSupportedFeatureLevel();
            if (maxLevel > D3D_FEATURE_LEVEL_11_0)
            {
                // Re-create with highest supported feature level
                m_Device.Reset();
                hr = D3D12CreateDevice(m_Adapter.Get(), maxLevel, IID_PPV_ARGS(&m_Device));
                if (FAILED(hr))
                {
                    SDL_LOG_ASSERT_FAIL("D3D12CreateDevice failed", "D3D12CreateDevice (max level) failed: 0x%08X", hr);
                    return;
                }
            }

            BOOL tearingSupported{};
            m_Factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearingSupported, sizeof(tearingSupported));
            m_bTearingSupported = tearingSupported;

            m_bTightAlignmentSupported = (featureSupport.TightAlignmentSupportTier() != D3D12_TIGHT_ALIGNMENT_TIER_NOT_SUPPORTED);
        }
        else
        {
            SDL_LOG_ASSERT_FAIL("featureSupport.Init failed", "featureSupport.Init failed: 0x%08X", hr);
        }

        m_Device->SetStablePowerState(true); // for consistent profiling results

        if (Config::Get().m_EnableValidation)
        {
            ComPtr<ID3D12InfoQueue> infoQueue;
            hr = m_Device.As(&infoQueue);
            if (SUCCEEDED(hr))
            {
                infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, TRUE);
                infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, TRUE);
                infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, TRUE);

                // Ignore specific warnings
                D3D12_MESSAGE_ID deniedMessages[] = {
                    D3D12_MESSAGE_ID_CREATERESOURCE_STATE_IGNORED,
                    // nvrhi asks every capability question through ID3D12Device::CheckFeatureSupport, which the
                    // Agility debug layer flags as superseded by ID3D12Device16::CheckFeatureSupport1 plus an
                    // explicit SDK version. The calls are nvrhi's, so there is nothing to fix on this side; only
                    // the capability *reporting* is clamped by CheckFeatureSupport1, not the runtime's feature
                    // support, so muting it hides no capability problem. Drop this entry once nvrhi moves over.
                    D3D12_MESSAGE_ID_DEPRECATED_API,
                };
                D3D12_INFO_QUEUE_FILTER filter = {};
                filter.DenyList.NumIDs = _countof(deniedMessages);
                filter.DenyList.pIDList = deniedMessages;
                infoQueue->AddStorageFilterEntries(&filter);

                m_InfoQueue = infoQueue;
            }
            else
            {
                SDL_LOG_ASSERT_FAIL("m_Device.As(ID3D12InfoQueue) failed", "m_Device.As(ID3D12InfoQueue) failed: 0x%08X", hr);
            }
        }

        auto CreateQueue = [&](D3D12_COMMAND_LIST_TYPE queueType, ComPtr<ID3D12CommandQueue>& outQueue)
        {
            D3D12_COMMAND_QUEUE_DESC queueDesc = {};
            queueDesc.Type = queueType;
            queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
            hr = m_Device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&outQueue));
            if (FAILED(hr))
            {
                SDL_LOG_ASSERT_FAIL("CreateCommandQueue failed", "CreateCommandQueue failed: 0x%08X", hr);
                return false;
            }
            return true;
        };
        
        CreateQueue(D3D12_COMMAND_LIST_TYPE_DIRECT, m_CommandQueue);
        CreateQueue(D3D12_COMMAND_LIST_TYPE_COPY, m_CopyQueue);

        MICROPROFILE_CONDITIONAL(m_MicroProfileGfxQueue = MICROPROFILE_GPU_INIT_QUEUE("GPU-Graphics-Queue"));

        nvrhi::d3d12::DeviceDesc nvrhiDesc;
        nvrhiDesc.pDevice = m_Device.Get();
        nvrhiDesc.pGraphicsCommandQueue = m_CommandQueue.Get();
        nvrhiDesc.pCopyCommandQueue = m_CopyQueue.Get();
        nvrhiDesc.errorCB = &ms_NvrhiCallback;
        nvrhiDesc.enableHeapDirectlyIndexed = true;
        // GpuPassTimers keeps two frames' worth of per-scope timer queries; nvrhi sizes its timestamp heap
        // from this once, so the default of 256 would leave most scopes untimed.
        nvrhiDesc.maxTimerQueries = 1024;

        m_NvrhiDevice = nvrhi::d3d12::createDevice(nvrhiDesc);

        if (Config::Get().m_EnableValidation)
        {
            m_NvrhiDevice = nvrhi::validation::createValidationLayer(m_NvrhiDevice);
        }

        // Initialize microprofile D3D12 GPU timers
        ID3D12CommandQueue* pGfxQueue = m_CommandQueue.Get();
        ID3D12CommandQueue* pCopyQueue = m_CopyQueue.Get();
        MicroProfileGpuInitD3D12(m_Device.Get(), 1, (void**)&pGfxQueue, (void**)&pCopyQueue);

        // ═══════════════════════════════════════════════════════════════
        // HDR display auto-detection (Layer 1: SDL3)
        // ═══════════════════════════════════════════════════════════════
        {
            SDL_DisplayID displayID = SDL_GetDisplayForWindow(window);
            if (displayID != 0)
            {
                SDL_PropertiesID props = SDL_GetDisplayProperties(displayID);
                m_bDisplaySupportsHDR = SDL_GetBooleanProperty(props, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);

                SDL_Log("Display HDR support: %s", m_bDisplaySupportsHDR ? "true" : "false");
            }
        }

        DrainDebugMessages();
    }

    void DrainDebugMessages()
    {
        if (!m_InfoQueue)
        {
            return;
        }

        const UINT64 messageCount = m_InfoQueue->GetNumStoredMessages();
        for (UINT64 i = 0; i < messageCount; ++i)
        {
            SIZE_T messageLength = 0;
            if (FAILED(m_InfoQueue->GetMessage(i, nullptr, &messageLength)) || messageLength == 0)
            {
                continue;
            }

            std::vector<char> buffer(messageLength);
            D3D12_MESSAGE* message = reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
            if (FAILED(m_InfoQueue->GetMessage(i, message, &messageLength)))
            {
                continue;
            }

            SDL_LogPriority priority;
            switch (message->Severity)
            {
            case D3D12_MESSAGE_SEVERITY_CORRUPTION:
            case D3D12_MESSAGE_SEVERITY_ERROR:
                priority = SDL_LOG_PRIORITY_ERROR;
                break;

            case D3D12_MESSAGE_SEVERITY_WARNING:
                priority = SDL_LOG_PRIORITY_WARN;
                break;

            default:
                // Informational messages are not what the log is for: only warnings and errors.
                continue;
            }

            SDL_LogMessage(SDL_LOG_CATEGORY_APPLICATION, priority, "[D3D12] %s",
                           message->pDescription != nullptr ? message->pDescription : "");
        }

        m_InfoQueue->ClearStoredMessages();
    }

    void ReleaseSwapchain() override
    {
        if (!m_SwapChain)
        {
            return;
        }

        SDL_Log("[RHI ] Releasing the swapchain");
        for (uint32_t i = 0; i < GraphicRHI::SwapchainImageCount; i++)
        {
            m_NvrhiSwapchainTextures[i] = nullptr;
        }
        m_SwapChain.Reset();
    }

    void Shutdown() override
    {
        if (m_Device && m_CommandQueue)
        {
            ComPtr<ID3D12Fence> fence;
            if (SUCCEEDED(m_Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            {
                HANDLE event = CreateEventEx(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
                if (event)
                {
                    m_CommandQueue->Signal(fence.Get(), 1);
                    if (fence->GetCompletedValue() < 1)
                    {
                        fence->SetEventOnCompletion(1, event);
                        WaitForSingleObject(event, INFINITE);
                    }
                    CloseHandle(event);
                }
                else
                {
                    SDL_LOG_ASSERT_FAIL("CreateEventEx failed", "Failed to create event for GPU sync during shutdown");
                }
            }
            else
            {
                SDL_LOG_ASSERT_FAIL("CreateFence failed", "Failed to create fence for GPU sync during shutdown");
            }
        }

        // Last chance to see teardown messages: the queue below is the device's.
        DrainDebugMessages();

        // Nothing may release a GPU resource after this line: the Context dies with the device.
        SDL_Log("[RHI ] Releasing the nvrhi device and the DXGI objects");
        ReleaseSwapchain();
        m_NvrhiDevice = nullptr;

        m_CommandQueue.Reset();
        m_Device.Reset();
        m_Factory.Reset();
        m_Adapter.Reset();
    }

    bool CreateSwapchain(uint32_t width, uint32_t height) override
    {
        if (m_Window == nullptr)
        {
            SDL_LOG_ASSERT_FAIL("SDL Window is null", "SDL Window is null during swapchain creation");
            return false;
        }

        DXGI_SWAP_CHAIN_DESC1 swapChainDesc = {};
        swapChainDesc.Width = width;
        swapChainDesc.Height = height;
        // Auto-detect best swap chain format based on HDR display support
        const bool useHDR = m_bDisplaySupportsHDR;
        swapChainDesc.Format = useHDR ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
        swapChainDesc.SampleDesc.Count = 1;
        swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swapChainDesc.BufferCount = GraphicRHI::SwapchainImageCount;
        swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        swapChainDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        swapChainDesc.Scaling = DXGI_SCALING_NONE;
        swapChainDesc.Flags = m_bTearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

        HWND hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(m_Window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);

        ComPtr<IDXGISwapChain1> swapChain1;
        HRESULT hr = m_Factory->CreateSwapChainForHwnd(m_CommandQueue.Get(), hwnd, &swapChainDesc, nullptr, nullptr, &swapChain1);
        if (FAILED(hr))
        {
            SDL_LOG_ASSERT_FAIL("CreateSwapChainForHwnd failed", "CreateSwapChainForHwnd failed: 0x%08X", hr);
            return false;
        }

        hr = swapChain1.As(&m_SwapChain);
        if (FAILED(hr))
        {
            SDL_LOG_ASSERT_FAIL("IDXGISwapChain1::As(IDXGISwapChain3) failed", "Failed to cast swapchain to IDXGISwapChain3: 0x%08X", hr);
            return false;
        }

        // ═══════════════════════════════════════════════════════════════
        // HDR: Set scRGB color space on the swap chain (Layer 2: DXGI)
        // ═══════════════════════════════════════════════════════════════
        if (useHDR)
        {
            ComPtr<IDXGISwapChain4> swapChain4;
            if (SUCCEEDED(m_SwapChain.As(&swapChain4)))
            {
                UINT colorSpaceSupport = 0;
                HRESULT csHr = swapChain4->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &colorSpaceSupport);
                if (SUCCEEDED(csHr) && (colorSpaceSupport & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
                {
                    swapChain4->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
                    m_bIsHDR = true;
                    m_SwapchainFormat = nvrhi::Format::RGBA16_FLOAT;

                    // Layer 3: Query display peak luminance
                    ComPtr<IDXGIOutput> output;
                    if (SUCCEEDED(m_SwapChain->GetContainingOutput(&output)))
                    {
                        ComPtr<IDXGIOutput6> output6;
                        if (SUCCEEDED(output.As(&output6)))
                        {
                            DXGI_OUTPUT_DESC1 desc1;
                            if (SUCCEEDED(output6->GetDesc1(&desc1)))
                            {
                                m_MaxDisplayNits = desc1.MaxLuminance;
                                // Sanity check: clamp to reasonable range
                                if (m_MaxDisplayNits <= 0.0f || m_MaxDisplayNits > 10000.0f)
                                    m_MaxDisplayNits = 1000.0f;

                                SDL_Log("HDR display detected; using HDR swapchain format (scRGB) with peak luminance %.1f nits.", m_MaxDisplayNits);
                            }
                        }
                    }
                }
                else
                {
                    // scRGB not supported by GPU/driver, fall back to SDR
                    m_bIsHDR = false;
                    m_SwapchainFormat = nvrhi::Format::RGBA8_UNORM;
                    m_MaxDisplayNits = 80.0f;
                    SDL_Log("HDR display detected but scRGB color space not supported; falling back to SDR.");
                }
            }
            else
            {
                // IDXGISwapChain4 not available, fall back to SDR
                m_bIsHDR = false;
                m_SwapchainFormat = nvrhi::Format::RGBA8_UNORM;
                m_MaxDisplayNits = 80.0f;
                SDL_Log("HDR display detected but IDXGISwapChain4 not available; falling back to SDR.");
            }
        }
        else
        {
            m_bIsHDR = false;
            m_SwapchainFormat = nvrhi::Format::RGBA8_UNORM;
            m_MaxDisplayNits = 80.0f;
            SDL_Log("SDR display detected; using standard SDR swapchain format.");
        }

        m_SwapchainExtent = { width, height };

        for (uint32_t i = 0; i < GraphicRHI::SwapchainImageCount; i++)
        {
            ComPtr<ID3D12Resource> backBuffer;
            hr = m_SwapChain->GetBuffer(i, IID_PPV_ARGS(&backBuffer));
            if (FAILED(hr))
            {
                SDL_LOG_ASSERT_FAIL("IDXGISwapChain3::GetBuffer failed", "Failed to get swapchain buffer %u: 0x%08X", i, hr);
                return false;
            }

            nvrhi::TextureDesc textureDesc;
            textureDesc.width = width;
            textureDesc.height = height;
            textureDesc.format = m_SwapchainFormat;
            textureDesc.debugName = "Swapchain Buffer";
            textureDesc.initialState = nvrhi::ResourceStates::Present;
            textureDesc.keepInitialState = true;
            textureDesc.isRenderTarget = true;

            m_NvrhiSwapchainTextures[i] = m_NvrhiDevice->createHandleForNativeTexture(nvrhi::ObjectTypes::D3D12_Resource, nvrhi::Object(backBuffer.Get()), textureDesc);
            if (!m_NvrhiSwapchainTextures[i])
            {
                SDL_LOG_ASSERT_FAIL("NVRHI createHandleForNativeTexture failed", "Failed to wrap back buffer %u into NVRHI handle", i);
                return false;
            }
        }

        return true;
    }

    bool AcquireNextSwapchainImage(uint32_t* outImageIndex) override
    {
        if (!m_SwapChain)
        {
            SDL_LOG_ASSERT_FAIL("Swapchain is null", "AcquireNextSwapchainImage called with null swapchain");
            return false;
        }
        *outImageIndex = m_SwapChain->GetCurrentBackBufferIndex();
        return true;
    }

    bool PresentSwapchain(uint32_t imageIndex) override
    {
        if (!m_SwapChain)
        {
            SDL_LOG_ASSERT_FAIL("Swapchain is null", "PresentSwapchain called with null swapchain");
            return false;
        }

        const UINT kSyncInterval = 0; // 0: no vsync, 1: vsync

        // When using sync interval 0, it is recommended to always pass the tearing flag when it is supported.
        const UINT kFlags = (kSyncInterval == 0 && m_bTearingSupported) ? DXGI_PRESENT_ALLOW_TEARING : 0;

        HRESULT hr = m_SwapChain->Present(kSyncInterval, kFlags);
        if (FAILED(hr))
        {
            SDL_LOG_ASSERT_FAIL("IDXGISwapChain3::Present failed", "Swapchain Presentation failed: 0x%08X", hr);
            return false;
        }

        DrainDebugMessages();
        return true;
    }

    float GetVRAMUsageMB() const override
    {
        if (!m_Adapter) return 0.0f;

        ComPtr<IDXGIAdapter3> adapter3;
        if (SUCCEEDED(m_Adapter.As(&adapter3)))
        {
            DXGI_QUERY_VIDEO_MEMORY_INFO info;
            if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
            {
                return static_cast<float>(BYTES_TO_MB(info.CurrentUsage));
            }
        }
        return 0.0f;
    }

    uint64_t GetVRAMBudgetBytes() const override
    {
        if (!m_Adapter) return 0;

        ComPtr<IDXGIAdapter3> adapter3;
        if (SUCCEEDED(m_Adapter.As(&adapter3)))
        {
            DXGI_QUERY_VIDEO_MEMORY_INFO info;
            if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
                return info.Budget;
        }
        return 0;
    }

    uint64_t GetVRAMTotalBytes() const override
    {
        if (!m_Adapter) return 0;

        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(m_Adapter->GetDesc(&desc)))
            return desc.DedicatedVideoMemory;
        return 0;
    }

    nvrhi::GraphicsAPI GetGraphicsAPI() const override { return nvrhi::GraphicsAPI::D3D12; }

    void SetCommandListDebugName(const nvrhi::CommandListHandle& commandList, std::string_view name) override
    {
        if (name.empty())
            return;

        nvrhi::Object obj = commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList);
        if (obj.pointer)
        {
            ID3D12GraphicsCommandList* pCmd = static_cast<ID3D12GraphicsCommandList*>(obj.pointer);
            if (pCmd)
            {
                int len = ::MultiByteToWideChar(CP_UTF8, 0, name.data(), (int)name.size(), nullptr, 0);
                if (len > 0)
                {
                    std::wstring wname(len, L'\0');
                    ::MultiByteToWideChar(CP_UTF8, 0, name.data(), (int)name.size(), &wname[0], len);
                    pCmd->SetName(wname.c_str());
                }
            }
        }
    }
};

std::unique_ptr<GraphicRHI> CreateD3D12GraphicRHI()
{
    return std::make_unique<D3D12GraphicRHI>();
}
