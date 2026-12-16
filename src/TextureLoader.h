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