#include "DirectStorage.h"
#include "GraphicRHI.h"

#include <dstorage.h>
#include <wrl/client.h>

namespace
{

using Microsoft::WRL::ComPtr;

constexpr uint32_t kStatusCapacity = 64;
constexpr size_t kFenceRingSize = 4;

void LogHResult(const char* operation, HRESULT hr)
{
    SDL_Log("[DirectStorage] %s failed: 0x%08X", operation, static_cast<uint32_t>(hr));
}

void LogCompressionSupport(IDStorageQueue2* queue, DSTORAGE_COMPRESSION_FORMAT format, const char* formatName)
{
    const DSTORAGE_COMPRESSION_SUPPORT support = queue->GetCompressionSupport(format);
    const char* path = (support & DSTORAGE_COMPRESSION_SUPPORT_GPU_OPTIMIZED) ? "GPU optimized"
                     : (support & DSTORAGE_COMPRESSION_SUPPORT_GPU_FALLBACK) ? "GPU fallback shader"
                     : (support & DSTORAGE_COMPRESSION_SUPPORT_CPU_FALLBACK) ? "CPU fallback"
                     : "none";
    SDL_Log("[DirectStorage] %s decompression path: %s (flags 0x%X)", formatName, path,
            static_cast<uint32_t>(support));
}

uint32_t LogQueueErrorRecords(IDStorageQueue1* queue, const char* queueName)
{
    if (!queue)
        return 0;

    HANDLE errorEvent = queue->GetErrorEvent();
    const bool bSignaled = errorEvent != nullptr && WaitForSingleObject(errorEvent, 0) == WAIT_OBJECT_0;
    if (errorEvent)
        CloseHandle(errorEvent);

    if (!bSignaled)
    {
        SDL_Log("[DirectStorage] Queue '%s' error records: 0", queueName);
        return 0;
    }

    DSTORAGE_ERROR_RECORD record{};
    queue->RetrieveErrorRecord(&record);
    SDL_Log("[DirectStorage] Queue '%s' error records: %u (first HResult 0x%08X, command type %d)", queueName,
            record.FailureCount, static_cast<uint32_t>(record.FirstFailure.HResult),
            static_cast<int>(record.FirstFailure.CommandType));
    return record.FailureCount;
}

} // namespace

struct DirectStorage::Impl
{
    ComPtr<IDStorageFactory1> m_Factory;
    ComPtr<IDStorageQueue4> m_MetadataQueue;
    ComPtr<IDStorageQueue4> m_GpuQueue;
    ComPtr<IDStorageStatusArray> m_MetadataStatusArray;
    ComPtr<IDStorageStatusArray> m_GpuStatusArray;
    std::array<ComPtr<ID3D12Fence>, kFenceRingSize> m_Fences;
    bool m_bInitialized = false;

    ~Impl()
    {
        Shutdown();
    }

    bool Initialize(GraphicRHI& rhi, uint32_t stagingMiB, uint32_t queueCapacity)
    {
        ID3D12Device* device = static_cast<ID3D12Device*>(rhi.GetNativeD3D12Device());
        if (!device)
        {
            SDL_Log("[DirectStorage] RHI has no D3D12 device");
            return false;
        }

        // Configuration must precede the first DStorageGetFactory call; zero-init selects the runtime defaults.
        DSTORAGE_CONFIGURATION2 configuration{};
        HRESULT hr = DStorageSetConfiguration2(&configuration);
        if (FAILED(hr))
        {
            LogHResult("DStorageSetConfiguration2", hr);
            return false;
        }

        hr = DStorageGetFactory(IID_PPV_ARGS(m_Factory.ReleaseAndGetAddressOf()));
        if (FAILED(hr))
        {
            LogHResult("DStorageGetFactory", hr);
            return false;
        }

        m_Factory->SetDebugFlags(DSTORAGE_DEBUG_SHOW_ERRORS);

        if (stagingMiB > 0)
        {
            const uint64_t stagingBytes = static_cast<uint64_t>(stagingMiB) * 1024ull * 1024ull;
            if (stagingBytes > std::numeric_limits<UINT32>::max())
            {
                SDL_Log("[DirectStorage] Staging buffer size %u MiB exceeds the UINT32 byte limit", stagingMiB);
                return false;
            }
            hr = m_Factory->SetStagingBufferSize(static_cast<UINT32>(stagingBytes));
            if (FAILED(hr))
            {
                LogHResult("SetStagingBufferSize", hr);
                return false;
            }
            SDL_Log("[DirectStorage] Staging buffer size: %u MiB", stagingMiB);
        }
        else
        {
            SDL_Log("[DirectStorage] Staging buffer size: DirectStorage default");
        }

        const uint32_t capacity = std::clamp(queueCapacity, static_cast<uint32_t>(DSTORAGE_MIN_QUEUE_CAPACITY),
                                             static_cast<uint32_t>(DSTORAGE_MAX_QUEUE_CAPACITY));
        if (capacity != queueCapacity)
        {
            SDL_Log("[DirectStorage] Queue capacity %u outside [%u, %u]; using %u", queueCapacity,
                    static_cast<uint32_t>(DSTORAGE_MIN_QUEUE_CAPACITY),
                    static_cast<uint32_t>(DSTORAGE_MAX_QUEUE_CAPACITY), capacity);
        }

        if (!CreateQueue("HobbyRenderer CPU metadata", nullptr, capacity, m_MetadataQueue, m_MetadataStatusArray))
            return false;
        if (!CreateQueue("HobbyRenderer GPU", device, capacity, m_GpuQueue, m_GpuStatusArray))
            return false;

        for (ComPtr<ID3D12Fence>& fence : m_Fences)
        {
            void* nativeFence = rhi.CreateNativeD3D12Fence(0);
            if (!nativeFence)
            {
                SDL_Log("[DirectStorage] Completion fence creation failed");
                return false;
            }
            fence.Attach(static_cast<ID3D12Fence*>(nativeFence));
        }
        SDL_Log("[DirectStorage] Completion fence ring: %zu fences", m_Fences.size());

        LogCompressionSupport(m_GpuQueue.Get(), DSTORAGE_COMPRESSION_FORMAT_GDEFLATE, "GDeflate");
        LogCompressionSupport(m_GpuQueue.Get(), DSTORAGE_COMPRESSION_FORMAT_ZSTD, "Zstd");

        m_bInitialized = true;
        SDL_Log("[DirectStorage] Initialized (SDK %u)", static_cast<uint32_t>(DSTORAGE_SDK_VERSION));
        return true;
    }

    bool CreateQueue(const char* name, ID3D12Device* device, uint32_t capacity,
                     ComPtr<IDStorageQueue4>& outQueue, ComPtr<IDStorageStatusArray>& outStatusArray)
    {
        DSTORAGE_QUEUE_DESC1 desc{};
        desc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        desc.Capacity = static_cast<UINT16>(capacity);
        desc.Priority = DSTORAGE_PRIORITY_NORMAL;
        desc.Name = name;
        desc.Device = device;
        desc.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
        desc.UsesGaclShuffleTransform = FALSE;

        HRESULT hr = m_Factory->CreateQueue1(&desc, IID_PPV_ARGS(outQueue.ReleaseAndGetAddressOf()));
        if (FAILED(hr))
        {
            LogHResult("CreateQueue1", hr);
            return false;
        }

        hr = m_Factory->CreateStatusArray(kStatusCapacity, name, IID_PPV_ARGS(outStatusArray.ReleaseAndGetAddressOf()));
        if (FAILED(hr))
        {
            LogHResult("CreateStatusArray", hr);
            return false;
        }

        SDL_Log("[DirectStorage] Queue '%s' created: capacity %u, source FILE, format NONE, GACL off, device %s",
                name, capacity, device ? "D3D12" : "none");
        return true;
    }

    void Shutdown()
    {
        if (!m_Factory && !m_MetadataQueue && !m_GpuQueue)
            return;

        if (m_bInitialized)
        {
            uint32_t failures = LogQueueErrorRecords(m_MetadataQueue.Get(), "HobbyRenderer CPU metadata");
            failures += LogQueueErrorRecords(m_GpuQueue.Get(), "HobbyRenderer GPU");
            SDL_Log("[DirectStorage] Shutdown error records: %u", failures);
        }

        if (m_MetadataQueue)
            m_MetadataQueue->Close();
        if (m_GpuQueue)
            m_GpuQueue->Close();

        m_MetadataStatusArray.Reset();
        m_GpuStatusArray.Reset();
        for (ComPtr<ID3D12Fence>& fence : m_Fences)
            fence.Reset();
        m_MetadataQueue.Reset();
        m_GpuQueue.Reset();
        m_Factory.Reset();
        m_bInitialized = false;

        SDL_Log("[DirectStorage] Shutdown complete");
    }
};

DirectStorage::DirectStorage() = default;

DirectStorage::~DirectStorage()
{
    Shutdown();
}

bool DirectStorage::Initialize(GraphicRHI& rhi, uint32_t stagingMiB, uint32_t queueCapacity)
{
    Shutdown();

    std::unique_ptr<Impl> impl = std::make_unique<Impl>();
    if (!impl->Initialize(rhi, stagingMiB, queueCapacity))
        return false;

    m_Impl = std::move(impl);
    return true;
}

void DirectStorage::Shutdown()
{
    if (m_Impl)
        m_Impl->Shutdown();
    m_Impl.reset();
}

bool DirectStorage::IsAvailable() const
{
    return m_Impl != nullptr && m_Impl->m_bInitialized;
}
