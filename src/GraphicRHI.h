#pragma once
class NvrhiErrorCallback : public nvrhi::IMessageCallback
{
public:
    void message(nvrhi::MessageSeverity severity, const char* messageText) override;
};

struct TextureCopyFootprint
{
    uint64_t m_Offset = 0;
    uint64_t m_RowSize = 0;
    uint32_t m_RowPitch = 0;
    uint32_t m_NumRows = 0;
    uint32_t m_Width = 0;
    uint32_t m_Height = 0;
    uint32_t m_Depth = 0;
};

class GraphicRHI
{
public:

    nvrhi::DeviceHandle m_NvrhiDevice;

    static constexpr uint32_t SwapchainImageCount = 2;
    nvrhi::TextureHandle m_NvrhiSwapchainTextures[GraphicRHI::SwapchainImageCount];
    nvrhi::Format m_SwapchainFormat = nvrhi::Format::UNKNOWN;
    Vector2U m_SwapchainExtent = {0, 0};

    // HDR display support: detected in Initialize(), consumed by HDRRenderer
    bool m_bIsHDR = false;
    float m_MaxDisplayNits = 80.0f;  // SDR default (80 nits). Updated by D3D12RHI CreateSwapchain.

    inline static NvrhiErrorCallback ms_NvrhiCallback;

    virtual ~GraphicRHI() = default;

    // Native D3D12 device behind the nvrhi device. Borrowed; valid until the RHI shuts down.
    void* GetNativeD3D12Device() const
    {
        if (!m_NvrhiDevice)
            return nullptr;
        return m_NvrhiDevice->getNativeObject(nvrhi::ObjectTypes::D3D12_Device).pointer;
    }

    // Creates a new ID3D12Fence reference (refcount 1). The caller owns it and releases it through COM.
    virtual void* CreateNativeD3D12Fence(uint64_t initialValue) = 0;
    // Queue-level fence ordering used by DirectStorage (raw D3D12 stays in D3D12RHI.cpp).
    virtual void QueueSignalNativeFence(void* nativeFence, uint64_t value) = 0;
    virtual void QueueWaitNativeFence(void* nativeFence, uint64_t value) = 0;

    // Native texture resource pointer for DirectStorage destination requests.
    void* GetNativeD3D12TextureResource(const nvrhi::TextureHandle& texture) const
    {
        if (!texture)
            return nullptr;
        return texture->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource).pointer;
    }

    // D3D12 copyable-footprint layout for a texture subresource range; used by the committed texture cook.
    virtual bool GetTextureCopyableFootprints(const nvrhi::TextureDesc& desc,
        uint32_t firstSubresource, uint32_t numSubresources,
        std::vector<TextureCopyFootprint>& outFootprints, uint64_t& outTotalBytes) = 0;

    virtual void Initialize(SDL_Window* window) = 0;
    // Releases the device and every object the RHI owns. Called from ~D3D12GraphicRHI, i.e. when
    // Renderer's m_RHI is destroyed, so that the device outlives every subsystem holding nvrhi
    // resources. Do not call it while such resources are still alive; use ReleaseSwapchain().
    virtual void Shutdown() = 0;
    // Releases only the presentation resources (back buffers + swapchain) so the window can be
    // destroyed while the device itself stays alive for the remaining owners.
    virtual void ReleaseSwapchain() = 0;
    virtual bool CreateSwapchain(uint32_t width, uint32_t height) = 0;
    virtual bool AcquireNextSwapchainImage(uint32_t* outImageIndex) = 0;
    virtual bool PresentSwapchain(uint32_t imageIndex) = 0;

    virtual float GetVRAMUsageMB() const = 0;

    // What the OS currently lets this application use (DXGI's local-segment budget), and the card's own dedicated
    // memory. The streaming budget defaults to the budget: it is the number the OS will actually enforce, and the
    // total is what a slider should offer as its upper end.
    virtual uint64_t GetVRAMBudgetBytes() const = 0;
    virtual uint64_t GetVRAMTotalBytes() const = 0;

    virtual nvrhi::GraphicsAPI GetGraphicsAPI() const = 0;

    // Optional: set a debug name on an internal command list's native object
    virtual void SetCommandListDebugName(const nvrhi::CommandListHandle& /*commandList*/, std::string_view /*name*/) { }
};

inline std::unique_ptr<GraphicRHI> CreateGraphicRHI()
{
    // Forward declarations of factory functions
    extern std::unique_ptr<GraphicRHI> CreateD3D12GraphicRHI();
    return CreateD3D12GraphicRHI();
}
