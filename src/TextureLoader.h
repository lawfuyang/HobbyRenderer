#pragma once

#include <nvrhi/nvrhi.h>
#include "shaders/srrhi/cpp/Common.h"

class MemoryMappedDataReader; // defined in Utilities.h
class GraphicRHI;
class DirectStorage;

void UploadTexture(nvrhi::ICommandList* cmd, nvrhi::ITexture* texture, const nvrhi::TextureDesc& desc, const void* data, size_t dataSize = 0);

// Loads committed textures from a cooked copyable-footprint sidecar through DirectStorage.
// The sidecar is generated on first use and invalidated by the source DDS path's size and write time.
class CommittedTextureLoader
{
public:
    CommittedTextureLoader(GraphicRHI& rhi, DirectStorage& directStorage, nvrhi::ICommandList* cmd);
    ~CommittedTextureLoader();

    CommittedTextureLoader(const CommittedTextureLoader&) = delete;
    CommittedTextureLoader& operator=(const CommittedTextureLoader&) = delete;

    // Returns false when the texture should use the existing CPU upload path; ioData is left intact then.
    bool TryLoadTexture(std::string_view fullPath, const nvrhi::TextureDesc& desc,
        std::unique_ptr<MemoryMappedDataReader>& ioData, nvrhi::TextureHandle& outTexture);

    // Waits for all submitted batches and transitions the loaded textures to their first-use state.
    void Finish();

    uint32_t GetTextureCount() const;
    uint32_t GetBandCount() const;
    uint64_t GetCompressedBytes() const;
    uint64_t GetUncompressedBytes() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
};

struct TiledTextureTileRecord
{
    uint64_t m_FileOffset = 0;
    uint32_t m_CompressedSize = 0;
    uint32_t m_UncompressedSize = 0;
    uint32_t m_MipLevel = 0;
    uint32_t m_TileX = 0;
    uint32_t m_TileY = 0;
};

struct TiledTexturePackedRecord
{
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

// Cooked tile-streaming sidecar for one tiled (sampler-feedback) texture. Standard tiles are stored in
// CopyTiles linear-in-64KiB-tile layout; packed mips are stored in copyable-footprint layout for
// DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION.
class TiledTextureCache
{
public:
    TiledTextureCache();
    ~TiledTextureCache();

    TiledTextureCache(const TiledTextureCache&) = delete;
    TiledTextureCache& operator=(const TiledTextureCache&) = delete;

    bool IsValid() const { return m_bValid; }
    const nvrhi::TextureDesc& GetDesc() const { return m_Desc; }
    const nvrhi::TileShape& GetTileShape() const { return m_TileShape; }
    uint32_t GetNumStandardTiles() const { return static_cast<uint32_t>(m_Tiles.size()); }

    const TiledTextureTileRecord* GetTileRecord(uint32_t tileIndex) const
    {
        return tileIndex < m_Tiles.size() ? &m_Tiles[tileIndex] : nullptr;
    }

    const std::vector<TiledTexturePackedRecord>& GetPackedRecords() const { return m_PackedRecords; }

    // Opens the sidecar through DirectStorage on first use; returns 0 (invalid) when opening fails.
    uint32_t GetOrOpenFile(DirectStorage& directStorage);
    void CloseFile(DirectStorage& directStorage);

private:
    friend std::shared_ptr<TiledTextureCache> EnsureTiledTextureCache(
        const std::filesystem::path& sourcePath,
        const nvrhi::TextureDesc& desc,
        const void* sourceData,
        size_t sourceDataSize,
        const size_t mipDataOffsets[srrhi::CommonConsts::MAX_MIP_COUNT],
        const nvrhi::TileShape& tileShape,
        const nvrhi::PackedMipDesc& packedMipDesc,
        const std::array<nvrhi::SubresourceTiling, 16>& subresourceTilings,
        GraphicRHI& rhi,
        bool& outCooked);

    std::filesystem::path m_Path;
    nvrhi::TextureDesc m_Desc;
    nvrhi::TileShape m_TileShape;
    nvrhi::PackedMipDesc m_PackedMipDesc;
    std::vector<TiledTextureTileRecord> m_Tiles;
    std::vector<TiledTexturePackedRecord> m_PackedRecords;
    uint32_t m_FileHandle = 0;
    bool m_bValid = false;
};

std::shared_ptr<TiledTextureCache> EnsureTiledTextureCache(
    const std::filesystem::path& sourcePath,
    const nvrhi::TextureDesc& desc,
    const void* sourceData,
    size_t sourceDataSize,
    const size_t mipDataOffsets[srrhi::CommonConsts::MAX_MIP_COUNT],
    const nvrhi::TileShape& tileShape,
    const nvrhi::PackedMipDesc& packedMipDesc,
    const std::array<nvrhi::SubresourceTiling, 16>& subresourceTilings,
    GraphicRHI& rhi,
    bool& outCooked);

bool LoadTexture(std::string_view filePath, nvrhi::TextureDesc& desc, std::unique_ptr<MemoryMappedDataReader>& data);
void LoadDDSTexture(std::string_view filePath, nvrhi::TextureDesc& desc, std::unique_ptr<MemoryMappedDataReader>& data);
void LoadSTBITexture(std::string_view filePath, nvrhi::TextureDesc& desc, std::unique_ptr<MemoryMappedDataReader>& data);

// Compute per-mip byte offsets within DDS pixel data using proper format-aware math.
// Fills outOffsets[m] with the byte offset (from start of pixel data) of each mip.
// Returns the number of mips written (desc.mipLevels, clamped to MAX_MIP_COUNT).
uint32_t ComputeDDSMipOffsets(const nvrhi::TextureDesc& desc, size_t outOffsets[srrhi::CommonConsts::MAX_MIP_COUNT]);

// Validates that the total data size computed from the offsets matches totalDataSize.
// Returns true if the DDS pixel data layout is consistent.
bool ValidateDDSMipOffsets(const nvrhi::TextureDesc& desc, const size_t offsets[srrhi::CommonConsts::MAX_MIP_COUNT], size_t totalDataSize);