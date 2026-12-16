#include "DirectStorage.h"
#include "GraphicRHI.h"

#include <dstorage.h>
#include <wrl/client.h>

namespace
{

using Microsoft::WRL::ComPtr;

constexpr uint32_t kStatusCapacity = 64;
constexpr uint32_t kBatchSlotCount = 16;
constexpr uint32_t kBatchHandleSlotMask = 0xFFu;
static_assert(kBatchSlotCount < kBatchHandleSlotMask + 1, "batch slot index must fit the handle");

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
    SDL_assert(queue != nullptr);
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

IDStorageCompressionCodec* GetGDeflateCodec()
{
    struct Holder
    {
        ComPtr<IDStorageCompressionCodec> m_Codec;
        bool m_bTried = false;
    };
    static thread_local Holder s_Holder;

    if (!s_Holder.m_bTried)
    {
        s_Holder.m_bTried = true;
        const HRESULT hr = DStorageCreateCompressionCodec(DSTORAGE_COMPRESSION_FORMAT_GDEFLATE, 0,
            IID_PPV_ARGS(s_Holder.m_Codec.ReleaseAndGetAddressOf()));
        if (FAILED(hr))
            LogHResult("DStorageCreateCompressionCodec(GDeflate)", hr);
    }
    return s_Holder.m_Codec.Get();
}

} // namespace

struct DirectStorage::Impl
{
    ComPtr<IDStorageFactory1> m_Factory;
    ComPtr<IDStorageQueue4> m_MetadataQueue;
    ComPtr<IDStorageQueue4> m_GpuQueue;
    ComPtr<IDStorageStatusArray> m_MetadataStatusArray;
    ComPtr<IDStorageStatusArray> m_GpuStatusArray;
    ComPtr<ID3D12Fence> m_GraphicsFence;
    std::array<ComPtr<ID3D12Fence>, kBatchSlotCount> m_BatchFences;
    std::array<uint64_t, kBatchSlotCount> m_BatchFenceValues{};
    std::array<uint32_t, kBatchSlotCount> m_BatchGenerations{};
    std::array<uint32_t, kBatchSlotCount> m_BatchRequestCounts{};
    std::array<bool, kBatchSlotCount> m_bBatchActive{};
    std::unordered_map<uint32_t, ComPtr<IDStorageFile>> m_Files;
    uint32_t m_NextFileHandle = 1;
    uint32_t m_MaxBatchRequests = 0;
    uint64_t m_GraphicsFenceValue = 0;
    GraphicRHI* m_Rhi = nullptr;
    bool m_bInitialized = false;

    ~Impl()
    {
        Shutdown();
    }

    bool CreateFence(GraphicRHI& rhi, ComPtr<ID3D12Fence>& outFence)
    {
        void* nativeFence = rhi.CreateNativeD3D12Fence(0);
        SDL_assert(nativeFence != nullptr);
        if (!nativeFence)
            return false;
        outFence.Attach(static_cast<ID3D12Fence*>(nativeFence));
        return true;
    }

    bool Initialize(GraphicRHI& rhi, uint32_t stagingMiB, uint32_t queueCapacity)
    {
        ID3D12Device* device = static_cast<ID3D12Device*>(rhi.GetNativeD3D12Device());
        SDL_assert(device != nullptr);
        if (!device)
        {
            SDL_Log("[DirectStorage] RHI has no D3D12 device");
            return false;
        }
        m_Rhi = &rhi;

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

        if (!CreateQueue("HobbyRenderer CPU metadata", nullptr, capacity, DSTORAGE_COMPRESSION_FORMAT_NONE, "NONE",
                         m_MetadataQueue, m_MetadataStatusArray))
            return false;
        if (!CreateQueue("HobbyRenderer GPU", device, capacity, DSTORAGE_COMPRESSION_FORMAT_GDEFLATE, "GDEFLATE",
                         m_GpuQueue, m_GpuStatusArray))
            return false;

        if (!CreateFence(rhi, m_GraphicsFence))
        {
            SDL_Log("[DirectStorage] Graphics ordering fence creation failed");
            return false;
        }
        for (ComPtr<ID3D12Fence>& fence : m_BatchFences)
        {
            if (!CreateFence(rhi, fence))
            {
                SDL_Log("[DirectStorage] Completion fence creation failed");
                return false;
            }
        }
        SDL_Log("[DirectStorage] Completion fence ring: %u fences", kBatchSlotCount);

        // A batch enqueues its requests plus one signal and one status entry; the queue's last slot is reserved.
        m_MaxBatchRequests = capacity > 3 ? capacity - 3 : 0;
        SDL_assert(m_MaxBatchRequests > 0);

        LogCompressionSupport(m_GpuQueue.Get(), DSTORAGE_COMPRESSION_FORMAT_GDEFLATE, "GDeflate");

        m_bInitialized = true;
        SDL_Log("[DirectStorage] Initialized (SDK %u)", static_cast<uint32_t>(DSTORAGE_SDK_VERSION));
        return true;
    }

    bool CreateQueue(const char* name, ID3D12Device* device, uint32_t capacity,
                     DSTORAGE_COMPRESSION_FORMAT format, const char* formatName,
                     ComPtr<IDStorageQueue4>& outQueue, ComPtr<IDStorageStatusArray>& outStatusArray)
    {
        DSTORAGE_QUEUE_DESC1 desc{};
        desc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        desc.Capacity = static_cast<UINT16>(capacity);
        desc.Priority = DSTORAGE_PRIORITY_NORMAL;
        desc.Name = name;
        desc.Device = device;
        desc.CompressionFormat = format;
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

        SDL_Log("[DirectStorage] Queue '%s' created: capacity %u, source FILE, format %s, GACL off, device %s",
                name, capacity, formatName, device ? "D3D12" : "none");
        return true;
    }

    FileHandle OpenFile(const std::filesystem::path& path)
    {
        SDL_assert(m_Factory != nullptr);
        if (!m_Factory)
            return kInvalidFile;

        ComPtr<IDStorageFile> file;
        const HRESULT hr = m_Factory->OpenFile(path.c_str(), IID_PPV_ARGS(file.ReleaseAndGetAddressOf()));
        if (FAILED(hr))
        {
            LogHResult("OpenFile", hr);
            return kInvalidFile;
        }

        const uint32_t handle = m_NextFileHandle++;
        m_Files.emplace(handle, std::move(file));
        return handle;
    }

    void CloseFile(FileHandle fileHandle)
    {
        const auto it = m_Files.find(fileHandle);
        if (it == m_Files.end())
            return;
        if (it->second)
            it->second->Close();
        m_Files.erase(it);
    }

    bool HasFreeBatchSlot() const
    {
        for (bool bActive : m_bBatchActive)
        {
            if (!bActive)
                return true;
        }
        return false;
    }

    uint32_t SubmitPreparedRequests(const std::vector<DSTORAGE_REQUEST>& dsRequests)
    {
        SDL_assert(m_Rhi != nullptr);
        if (!m_bInitialized || !m_Rhi || dsRequests.empty())
            return 0;
        SDL_assert(dsRequests.size() <= m_MaxBatchRequests);
        if (dsRequests.size() > m_MaxBatchRequests)
            return 0;

        uint32_t slot = kBatchSlotCount;
        for (uint32_t i = 0; i < kBatchSlotCount; ++i)
        {
            if (!m_bBatchActive[i])
            {
                slot = i;
                break;
            }
        }
        if (slot == kBatchSlotCount)
            return 0;

        // DirectStorage writes on its own internal queue: wait for the graphics queue's prior readers of these
        // destinations before overwriting them.
        ++m_GraphicsFenceValue;
        m_Rhi->QueueSignalNativeFence(m_GraphicsFence.Get(), m_GraphicsFenceValue);

        m_GpuQueue->EnqueueRequests(dsRequests.data(), static_cast<UINT>(dsRequests.size()),
            m_GraphicsFence.Get(), m_GraphicsFenceValue, DSTORAGE_ENQUEUE_REQUEST_FLAG_NONE);
        ++m_BatchFenceValues[slot];
        m_GpuQueue->EnqueueSignal(m_BatchFences[slot].Get(), m_BatchFenceValues[slot]);
        m_GpuQueue->EnqueueStatus(m_GpuStatusArray.Get(), slot);
        m_GpuQueue->Submit();

        ++m_BatchGenerations[slot];
        m_BatchRequestCounts[slot] = static_cast<uint32_t>(dsRequests.size());
        m_bBatchActive[slot] = true;
        return (m_BatchGenerations[slot] << 8) | (slot + 1);
    }

    uint32_t SubmitBufferBatch(FileHandle fileHandle, void* destinationResource,
                               std::span<const BufferRequest> requests)
    {
        SDL_assert(m_Rhi != nullptr);
        if (!m_bInitialized || !m_Rhi || requests.empty() || destinationResource == nullptr)
            return 0;
        SDL_assert(requests.size() <= m_MaxBatchRequests);
        if (requests.size() > m_MaxBatchRequests)
            return 0;

        const auto fileIt = m_Files.find(fileHandle);
        SDL_assert(fileIt != m_Files.end());
        if (fileIt == m_Files.end())
            return 0;

        std::vector<DSTORAGE_REQUEST> dsRequests;
        dsRequests.reserve(requests.size());
        for (const BufferRequest& src : requests)
        {
            DSTORAGE_REQUEST request{};
            request.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
            request.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_BUFFER;
            request.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_GDEFLATE;
            request.Options.GaclTransformType = DSTORAGE_GACL_SHUFFLE_TRANSFORM_NONE;
            request.Source.File.Source = fileIt->second.Get();
            request.Source.File.Offset = src.m_FileOffset;
            request.Source.File.Size = src.m_CompressedSize;
            request.Destination.Buffer.Resource = static_cast<ID3D12Resource*>(destinationResource);
            request.Destination.Buffer.Offset = src.m_DestinationOffset;
            request.Destination.Buffer.Size = src.m_UncompressedSize;
            request.UncompressedSize = src.m_UncompressedSize;
            dsRequests.push_back(request);
        }
        return SubmitPreparedRequests(dsRequests);
    }

    uint32_t SubmitTextureBatch(std::span<const TextureRegionRequest> requests)
    {
        SDL_assert(m_Rhi != nullptr);
        if (!m_bInitialized || !m_Rhi || requests.empty())
            return 0;
        SDL_assert(requests.size() <= m_MaxBatchRequests);
        if (requests.size() > m_MaxBatchRequests)
            return 0;

        std::vector<DSTORAGE_REQUEST> dsRequests;
        dsRequests.reserve(requests.size());
        for (const TextureRegionRequest& src : requests)
        {
            const auto fileIt = m_Files.find(src.m_File);
            SDL_assert(fileIt != m_Files.end());
            SDL_assert(src.m_DestinationResource != nullptr);
            if (fileIt == m_Files.end() || !src.m_DestinationResource)
                return 0;
            DSTORAGE_REQUEST request{};
            request.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
            request.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION;
            request.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_GDEFLATE;
            request.Options.GaclTransformType = DSTORAGE_GACL_SHUFFLE_TRANSFORM_NONE;
            request.Source.File.Source = fileIt->second.Get();
            request.Source.File.Offset = src.m_FileOffset;
            request.Source.File.Size = src.m_CompressedSize;
            request.Destination.Texture.Resource = static_cast<ID3D12Resource*>(src.m_DestinationResource);
            request.Destination.Texture.SubresourceIndex = src.m_Subresource;
            request.Destination.Texture.Region.left = src.m_RegionLeft;
            request.Destination.Texture.Region.top = src.m_RegionTop;
            request.Destination.Texture.Region.front = src.m_RegionFront;
            request.Destination.Texture.Region.right = src.m_RegionRight;
            request.Destination.Texture.Region.bottom = src.m_RegionBottom;
            request.Destination.Texture.Region.back = src.m_RegionBack;
            request.UncompressedSize = src.m_UncompressedSize;
            dsRequests.push_back(request);
        }
        return SubmitPreparedRequests(dsRequests);
    }

    uint32_t SubmitTileBatch(std::span<const TileRegionRequest> requests)
    {
        SDL_assert(m_Rhi != nullptr);
        if (!m_bInitialized || !m_Rhi || requests.empty())
            return 0;
        SDL_assert(requests.size() <= m_MaxBatchRequests);
        if (requests.size() > m_MaxBatchRequests)
            return 0;

        std::vector<DSTORAGE_REQUEST> dsRequests;
        dsRequests.reserve(requests.size());
        for (const TileRegionRequest& src : requests)
        {
            const auto fileIt = m_Files.find(src.m_File);
            SDL_assert(fileIt != m_Files.end());
            SDL_assert(src.m_DestinationResource != nullptr);
            if (fileIt == m_Files.end() || !src.m_DestinationResource)
                return 0;
            DSTORAGE_REQUEST request{};
            request.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
            request.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_TILES;
            request.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_GDEFLATE;
            request.Options.GaclTransformType = DSTORAGE_GACL_SHUFFLE_TRANSFORM_NONE;
            request.Source.File.Source = fileIt->second.Get();
            request.Source.File.Offset = src.m_FileOffset;
            request.Source.File.Size = src.m_CompressedSize;
            request.Destination.Tiles.Resource = static_cast<ID3D12Resource*>(src.m_DestinationResource);
            request.Destination.Tiles.TiledRegionStartCoordinate.X = src.m_TileX;
            request.Destination.Tiles.TiledRegionStartCoordinate.Y = src.m_TileY;
            request.Destination.Tiles.TiledRegionStartCoordinate.Z = src.m_TileZ;
            request.Destination.Tiles.TiledRegionStartCoordinate.Subresource = src.m_Subresource;
            request.Destination.Tiles.TileRegionSize.NumTiles = 1;
            request.Destination.Tiles.TileRegionSize.UseBox = FALSE;
            request.UncompressedSize = src.m_UncompressedSize;
            dsRequests.push_back(request);
        }
        return SubmitPreparedRequests(dsRequests);
    }

    BatchState PollBatch(uint32_t batch)
    {
        if (batch == 0)
            return BatchState::Invalid;
        const uint32_t slot = (batch & kBatchHandleSlotMask) - 1u;
        const uint32_t generation = batch >> 8;
        if (slot >= kBatchSlotCount)
        {
            SDL_assert(false);
            return BatchState::Invalid;
        }
        SDL_assert(m_bBatchActive[slot] && m_BatchGenerations[slot] == generation);
        if (!m_bBatchActive[slot] || m_BatchGenerations[slot] != generation)
            return BatchState::Invalid;

        const HRESULT hr = m_GpuStatusArray->GetHResult(slot);
        if (hr == E_PENDING)
            return BatchState::Pending;
        if (FAILED(hr))
        {
            SDL_Log("[DirectStorage] GPU batch %u failed: 0x%08X (%u requests)", batch,
                    static_cast<uint32_t>(hr), m_BatchRequestCounts[slot]);
            LogQueueErrorRecords(m_GpuQueue.Get(), "HobbyRenderer GPU");
            m_bBatchActive[slot] = false;
            return BatchState::Failed;
        }

        SDL_assert(SUCCEEDED(hr));
        m_Rhi->QueueWaitNativeFence(m_BatchFences[slot].Get(), m_BatchFenceValues[slot]);
        m_bBatchActive[slot] = false;
        return BatchState::Completed;
    }

    void Shutdown()
    {
        if (!m_Factory && !m_MetadataQueue && !m_GpuQueue)
            return;

        for (uint32_t slot = 0; slot < kBatchSlotCount; ++slot)
        {
            if (!m_bBatchActive[slot] || !m_GpuStatusArray)
                continue;
            HRESULT hr = E_PENDING;
            while ((hr = m_GpuStatusArray->GetHResult(slot)) == E_PENDING)
                SDL_Delay(1);
            if (FAILED(hr))
                SDL_Log("[DirectStorage] GPU buffer batch %u failed during shutdown: 0x%08X", slot,
                        static_cast<uint32_t>(hr));
            m_bBatchActive[slot] = false;
        }

        for (auto& entry : m_Files)
        {
            if (entry.second)
                entry.second->Close();
        }
        m_Files.clear();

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
        for (ComPtr<ID3D12Fence>& fence : m_BatchFences)
            fence.Reset();
        m_GraphicsFence.Reset();
        m_MetadataQueue.Reset();
        m_GpuQueue.Reset();
        m_Factory.Reset();
        m_Rhi = nullptr;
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

bool DirectStorage::CompressGDeflate(const void* rawData, size_t rawSize, std::vector<uint8_t>& outCompressed)
{
    SDL_assert(rawData != nullptr || rawSize == 0);
    if (rawSize == 0)
    {
        outCompressed.clear();
        return true;
    }

    IDStorageCompressionCodec* codec = GetGDeflateCodec();
    if (!codec)
        return false;

    const size_t bound = codec->CompressBufferBound(rawSize);
    if (bound == 0)
    {
        SDL_Log("[DirectStorage] GDeflate CompressBufferBound returned 0 for %zu bytes", rawSize);
        return false;
    }

    outCompressed.resize(bound);
    size_t compressedSize = 0;
    const HRESULT hr = codec->CompressBuffer(rawData, rawSize, DSTORAGE_COMPRESSION_DEFAULT,
                                             outCompressed.data(), outCompressed.size(), &compressedSize);
    if (FAILED(hr))
    {
        LogHResult("IDStorageCompressionCodec::CompressBuffer", hr);
        outCompressed.clear();
        return false;
    }
    outCompressed.resize(compressedSize);
    return true;
}

bool DirectStorage::DecompressGDeflate(const void* compressedData, size_t compressedSize, void* outRaw, size_t rawSize)
{
    SDL_assert(compressedData != nullptr || compressedSize == 0);
    SDL_assert(outRaw != nullptr || rawSize == 0);
    if (rawSize == 0)
        return true;

    IDStorageCompressionCodec* codec = GetGDeflateCodec();
    if (!codec)
        return false;

    size_t uncompressedSize = 0;
    const HRESULT hr = codec->DecompressBuffer(compressedData, compressedSize, outRaw, rawSize, &uncompressedSize);
    if (FAILED(hr))
    {
        LogHResult("IDStorageCompressionCodec::DecompressBuffer", hr);
        return false;
    }
    if (uncompressedSize != rawSize)
    {
        SDL_Log("[DirectStorage] GDeflate decompressed %zu bytes, expected %zu", uncompressedSize, rawSize);
        return false;
    }
    return true;
}

DirectStorage::FileHandle DirectStorage::OpenFile(const std::filesystem::path& path)
{
    return m_Impl ? m_Impl->OpenFile(path) : kInvalidFile;
}

void DirectStorage::CloseFile(FileHandle file)
{
    if (m_Impl)
        m_Impl->CloseFile(file);
}

uint32_t DirectStorage::GetMaxBatchRequests() const
{
    return m_Impl ? m_Impl->m_MaxBatchRequests : 0;
}

bool DirectStorage::HasFreeBatchSlot() const
{
    return m_Impl && m_Impl->HasFreeBatchSlot();
}

uint32_t DirectStorage::SubmitBufferBatch(FileHandle file, void* destinationResource,
                                          std::span<const BufferRequest> requests)
{
    return m_Impl ? m_Impl->SubmitBufferBatch(file, destinationResource, requests) : 0;
}

uint32_t DirectStorage::SubmitTextureBatch(std::span<const TextureRegionRequest> requests)
{
    return m_Impl ? m_Impl->SubmitTextureBatch(requests) : 0;
}

uint32_t DirectStorage::SubmitTileBatch(std::span<const TileRegionRequest> requests)
{
    return m_Impl ? m_Impl->SubmitTileBatch(requests) : 0;
}

DirectStorage::BatchState DirectStorage::PollBatch(uint32_t batch)
{
    return m_Impl ? m_Impl->PollBatch(batch) : BatchState::Invalid;
}
