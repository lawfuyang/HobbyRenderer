#pragma once

class GraphicRHI;

// Owns the DirectStorage factory, queues, status arrays and completion fence ring.
class DirectStorage
{
public:
    using FileHandle = uint32_t;
    static constexpr FileHandle kInvalidFile = 0;

    struct BufferRequest
    {
        uint64_t m_FileOffset = 0;
        uint32_t m_CompressedSize = 0;
        uint32_t m_UncompressedSize = 0;   // also the bytes written to the destination buffer
        uint64_t m_DestinationOffset = 0;
    };

    struct TextureRegionRequest
    {
        FileHandle m_File = kInvalidFile;
        void* m_DestinationResource = nullptr;
        uint64_t m_FileOffset = 0;
        uint32_t m_CompressedSize = 0;
        uint32_t m_UncompressedSize = 0;
        uint32_t m_Subresource = 0;
        uint32_t m_RegionLeft = 0;
        uint32_t m_RegionTop = 0;
        uint32_t m_RegionFront = 0;
        uint32_t m_RegionRight = 0;
        uint32_t m_RegionBottom = 0;
        uint32_t m_RegionBack = 0;
    };

    // One tile of a tiled texture; the source bytes must be in CopyTiles linear-in-64KiB-tile layout.
    struct TileRegionRequest
    {
        FileHandle m_File = kInvalidFile;
        void* m_DestinationResource = nullptr;
        uint64_t m_FileOffset = 0;
        uint32_t m_CompressedSize = 0;
        uint32_t m_UncompressedSize = 0;
        uint32_t m_Subresource = 0;
        uint32_t m_TileX = 0;
        uint32_t m_TileY = 0;
        uint32_t m_TileZ = 0;
    };

    enum class BatchState : uint32_t
    {
        Pending,
        Completed,
        Failed,
        Invalid
    };

    DirectStorage();
    ~DirectStorage();

    DirectStorage(const DirectStorage&) = delete;
    DirectStorage& operator=(const DirectStorage&) = delete;

    // Returns false on any failure; the caller should continue with DirectStorage disabled.
    bool Initialize(GraphicRHI& rhi, uint32_t stagingMiB, uint32_t queueCapacity);
    void Shutdown();
    bool IsAvailable() const;

    // Cook/verification codec; independent of queue initialization (used by the cooked-blob format).
    static bool CompressGDeflate(const void* rawData, size_t rawSize, std::vector<uint8_t>& outCompressed);
    static bool DecompressGDeflate(const void* compressedData, size_t compressedSize, void* outRaw, size_t rawSize);

    // Opens a file for GPU queue requests. Returns kInvalidFile on failure.
    FileHandle OpenFile(const std::filesystem::path& path);
    void CloseFile(FileHandle file);

    // Largest number of requests that fits in one batch alongside the fence/status entries.
    uint32_t GetMaxBatchRequests() const;

    // True when one completion-fence slot is free for a new batch.
    bool HasFreeBatchSlot() const;

    // Submits one batch of GDeflate-compressed file ranges into a destination buffer.
    // Returns a batch handle, or 0 when no batch slot is free or submission failed.
    uint32_t SubmitBufferBatch(FileHandle file, void* destinationResource,
                               std::span<const BufferRequest> requests);

    // Submits one batch of GDeflate-compressed file ranges into regions of destination textures.
    uint32_t SubmitTextureBatch(std::span<const TextureRegionRequest> requests);

    // Submits one batch of GDeflate-compressed 64 KiB tiles into tiled destination resources.
    uint32_t SubmitTileBatch(std::span<const TileRegionRequest> requests);

    // Polls a batch. A Completed batch has also ordered the graphics queue after the DirectStorage
    // completion fence, and both Completed and Failed release the batch slot.
    BatchState PollBatch(uint32_t batch);

private:
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
};
