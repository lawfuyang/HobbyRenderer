#include "TextureLoader.h"
#include "DirectStorage.h"
#include "GraphicRHI.h"
#include "TaskExecutor.h"
#include "Utilities.h"

#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STB_IMAGE_IMPLEMENTATION
#include "../external/stb_image.h"

const uint32_t DDS_MAGIC = 0x20534444; // 'DDS '
const uint32_t DDS_FOURCC_DX10 = 0x30315844; // 'DX10'
const uint32_t DDS_FOURCC_DXT1 = 0x31545844; // 'DXT1'
const uint32_t DDS_FOURCC_DXT3 = 0x33545844; // 'DXT3'
const uint32_t DDS_FOURCC_DXT5 = 0x35545844; // 'DXT5'
const uint32_t DDS_FOURCC_ATI1 = 0x55344342; // 'ATI1' (BC4)
const uint32_t DDS_FOURCC_ATI2 = 0x55354342; // 'ATI2' (BC5)

const uint32_t DDS_DDPF_FOURCC = 0x4;
const uint32_t DDS_DDPF_RGB = 0x40;

const uint32_t DDS_RESOURCE_MISC_TEXTURECUBE = 0x4;

const uint32_t DDS_RESOURCE_DIMENSION_TEXTURE1D = 2;
const uint32_t DDS_RESOURCE_DIMENSION_TEXTURE2D = 3;
const uint32_t DDS_RESOURCE_DIMENSION_TEXTURE3D = 4;

struct DDS_PIXELFORMAT
{
    uint32_t dwSize;
    uint32_t dwFlags;
    uint32_t dwFourCC;
    uint32_t dwRGBBitCount;
    uint32_t dwRBitMask;
    uint32_t dwGBitMask;
    uint32_t dwBBitMask;
    uint32_t dwABitMask;
};

struct DDS_HEADER
{
    uint32_t dwSize;
    uint32_t dwFlags;
    uint32_t dwHeight;
    uint32_t dwWidth;
    uint32_t dwPitchOrLinearSize;
    uint32_t dwDepth;
    uint32_t dwMipMapCount;
    uint32_t dwReserved1[11];
    DDS_PIXELFORMAT ddspf;
    uint32_t dwCaps;
    uint32_t dwCaps2;
    uint32_t dwCaps3;
    uint32_t dwCaps4;
    uint32_t dwReserved2;
};

struct DDS_HEADER_DXT10
{
    uint32_t dxgiFormat;
    uint32_t resourceDimension;
    uint32_t miscFlag;
    uint32_t arraySize;
    uint32_t miscFlags2;
};

static nvrhi::Format GetFormatFromDDS(const DDS_PIXELFORMAT& pf, bool hasDX10, const DDS_HEADER_DXT10& dx10)
{
    if (hasDX10)
    {
        switch (dx10.dxgiFormat)
        {
        case DXGI_FORMAT_R8G8B8A8_UNORM: return nvrhi::Format::RGBA8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return nvrhi::Format::SRGBA8_UNORM;
        case DXGI_FORMAT_R16G16_FLOAT: return nvrhi::Format::RG16_FLOAT;
        case DXGI_FORMAT_R16G16_UNORM: return nvrhi::Format::RG16_UNORM;
        case DXGI_FORMAT_BC1_UNORM: return nvrhi::Format::BC1_UNORM;
        case DXGI_FORMAT_BC1_UNORM_SRGB: return nvrhi::Format::BC1_UNORM_SRGB;
        case DXGI_FORMAT_BC2_UNORM: return nvrhi::Format::BC2_UNORM;
        case DXGI_FORMAT_BC2_UNORM_SRGB: return nvrhi::Format::BC2_UNORM_SRGB;
        case DXGI_FORMAT_BC3_UNORM: return nvrhi::Format::BC3_UNORM;
        case DXGI_FORMAT_BC3_UNORM_SRGB: return nvrhi::Format::BC3_UNORM_SRGB;
        case DXGI_FORMAT_BC4_UNORM: return nvrhi::Format::BC4_UNORM;
        case DXGI_FORMAT_BC4_SNORM: return nvrhi::Format::BC4_SNORM;
        case DXGI_FORMAT_BC5_UNORM: return nvrhi::Format::BC5_UNORM;
        case DXGI_FORMAT_BC5_SNORM: return nvrhi::Format::BC5_SNORM;
        case DXGI_FORMAT_BC6H_UF16: return nvrhi::Format::BC6H_UFLOAT;
        case DXGI_FORMAT_BC6H_SF16: return nvrhi::Format::BC6H_SFLOAT;
        case DXGI_FORMAT_BC7_UNORM: return nvrhi::Format::BC7_UNORM;
        case DXGI_FORMAT_BC7_UNORM_SRGB: return nvrhi::Format::BC7_UNORM_SRGB;
        default: SDL_LOG_ASSERT_FAIL("Unsupported DXGI format", "Unsupported DXGI format"); return nvrhi::Format::UNKNOWN;
        }
    }
    else
    {
        if (pf.dwFlags & DDS_DDPF_FOURCC)
        { // DDPF_FOURCC
            uint32_t fourCC = pf.dwFourCC;
            if (fourCC == DDS_FOURCC_DXT1) return nvrhi::Format::BC1_UNORM; // DXT1
            if (fourCC == DDS_FOURCC_DXT3) return nvrhi::Format::BC2_UNORM; // DXT3
            if (fourCC == DDS_FOURCC_DXT5) return nvrhi::Format::BC3_UNORM; // DXT5
            if (fourCC == DDS_FOURCC_ATI1) return nvrhi::Format::BC4_UNORM; // ATI1
            if (fourCC == DDS_FOURCC_ATI2) return nvrhi::Format::BC5_UNORM; // ATI2

            // Legacy D3DFMT values
            if (fourCC == 34)  return nvrhi::Format::RG16_UNORM;
            if (fourCC == 36)  return nvrhi::Format::RGBA16_UNORM;
            if (fourCC == 111) return nvrhi::Format::R16_FLOAT;
            if (fourCC == 112) return nvrhi::Format::RG16_FLOAT;
            if (fourCC == 113) return nvrhi::Format::RGBA16_FLOAT;
            if (fourCC == 114) return nvrhi::Format::R32_FLOAT;
            if (fourCC == 115) return nvrhi::Format::RG32_FLOAT;
            if (fourCC == 116) return nvrhi::Format::RGBA32_FLOAT;

            SDL_LOG_ASSERT_FAIL("Unsupported FourCC", "Unsupported FourCC: %u", fourCC);
            return nvrhi::Format::UNKNOWN;
        }
        else if (pf.dwFlags & DDS_DDPF_RGB)
        { // DDPF_RGB
            if (pf.dwRGBBitCount == 32) {
                if (pf.dwRBitMask == 0x00ff0000 && pf.dwGBitMask == 0x0000ff00 && pf.dwBBitMask == 0x000000ff && pf.dwABitMask == 0xff000000)
                {
                    return nvrhi::Format::RGBA8_UNORM;
                }
            }
            else if (pf.dwRGBBitCount == 24) {
                if (pf.dwRBitMask == 0x00ff0000 && pf.dwGBitMask == 0x0000ff00 && pf.dwBBitMask == 0x000000ff && pf.dwABitMask == 0x00000000)
                {
                    SDL_LOG_ASSERT_FAIL("24-bit RGB format not supported", "24-bit RGB format not supported");
                    return nvrhi::Format::UNKNOWN;
                }
            }
            SDL_LOG_ASSERT_FAIL("Unsupported RGB format", "Unsupported RGB format");
            return nvrhi::Format::UNKNOWN;
        }
        SDL_LOG_ASSERT_FAIL("Unsupported pixel format", "Unsupported pixel format");
        return nvrhi::Format::UNKNOWN;
    }
}

static nvrhi::TextureDimension GetDimensionFromDDS(bool hasDX10, const DDS_HEADER_DXT10& dx10, uint32_t& arraySize)
{
    if (hasDX10)
    {
        switch (dx10.resourceDimension)
        {
        case DDS_RESOURCE_DIMENSION_TEXTURE1D: return arraySize > 1 ? nvrhi::TextureDimension::Texture1DArray : nvrhi::TextureDimension::Texture1D;
        case DDS_RESOURCE_DIMENSION_TEXTURE2D:
        {
            if (dx10.miscFlag & DDS_RESOURCE_MISC_TEXTURECUBE)
            {
                arraySize = 6;
                return nvrhi::TextureDimension::TextureCube;
            }
            if (arraySize > 1) return nvrhi::TextureDimension::Texture2DArray;
            return nvrhi::TextureDimension::Texture2D;
        }
        case DDS_RESOURCE_DIMENSION_TEXTURE3D: return nvrhi::TextureDimension::Texture3D;
        default: return nvrhi::TextureDimension::Texture2D;
        }
    }
    return nvrhi::TextureDimension::Texture2D;
}

void LoadDDSTexture(std::string_view filePath, nvrhi::TextureDesc& desc, std::unique_ptr<MemoryMappedDataReader>& data)
{
    std::unique_ptr<MemoryMappedDataReader> mappedData = std::make_unique<MemoryMappedDataReader>(filePath);
    if (!mappedData->IsValid())
    {
        SDL_Log("Cannot map file", "Cannot map file: %s", std::string(filePath).c_str());
        return;
    }

    const uint8_t* ptr = static_cast<const uint8_t*>(mappedData->GetData());
    size_t size = mappedData->GetSize();

    if (size < sizeof(uint32_t) + sizeof(DDS_HEADER))
    {
        SDL_Log("Invalid DDS file size", "Invalid DDS file size");
        return;
    }

    // Copy the headers out of the mapping rather than aliasing it: the mapping is only
    // guaranteed to be byte-aligned, and no DDS_HEADER object lives in those bytes.
    uint32_t magic = 0;
    std::memcpy(&magic, ptr, sizeof(magic));
    if (magic != DDS_MAGIC)
    {
        SDL_Log("Not a DDS file", "Not a DDS file");
        return;
    }

    DDS_HEADER header{};
    std::memcpy(&header, ptr + sizeof(uint32_t), sizeof(header));
    if (header.dwSize != sizeof(DDS_HEADER))
    {
        SDL_Log("Invalid DDS header size", "Invalid DDS header size");
        return;
    }

    bool hasDX10 = (header.ddspf.dwFlags & DDS_DDPF_FOURCC) && (header.ddspf.dwFourCC == DDS_FOURCC_DX10);
    DDS_HEADER_DXT10 dx10Header = {};
    size_t offset = sizeof(uint32_t) + sizeof(DDS_HEADER);

    if (hasDX10)
    {
        if (size < offset + sizeof(DDS_HEADER_DXT10))
        {
            SDL_Log("Invalid DDS file size (DX10)", "Invalid DDS file size (DX10)");
            return;
        }
        std::memcpy(&dx10Header, ptr + offset, sizeof(dx10Header));
        offset += sizeof(DDS_HEADER_DXT10);
    }

    // Initialize TextureDesc
    desc.width = header.dwWidth;
    desc.height = header.dwHeight;
    desc.depth = header.dwDepth ? header.dwDepth : 1;
    desc.arraySize = hasDX10 ? dx10Header.arraySize : 1;
    // dwMipMapCount is taken straight from the file, so clamp it to the geometric maximum
    // for the dimensions and to MAX_MIP_COUNT (what the mip-offset and streaming code
    // assumes). Without this, `width >> mipLevel` can shift by >= 32, which is undefined
    // behavior, and UploadTexture would walk past the end of the decoded data.
    const uint32_t declaredMipLevels = header.dwMipMapCount ? header.dwMipMapCount : 1;
    uint32_t maxMipLevels = 1;
    for (uint32_t d = std::max({ desc.width, desc.height, desc.depth }); d > 1; d >>= 1)
        ++maxMipLevels;
    desc.mipLevels = std::min({ declaredMipLevels, maxMipLevels, srrhi::CommonConsts::MAX_MIP_COUNT });
    desc.format = GetFormatFromDDS(header.ddspf, hasDX10, dx10Header);
    desc.dimension = GetDimensionFromDDS(hasDX10, dx10Header, desc.arraySize);
    desc.initialState = nvrhi::ResourceStates::ShaderResource;
    desc.keepInitialState = true;

    mappedData->SetOffset(offset);
    data = std::move(mappedData);
}

void LoadSTBITexture(std::string_view filePath, nvrhi::TextureDesc& desc, std::unique_ptr<MemoryMappedDataReader>& data)
{
    // Map the raw file so stbi_load_from_memory can decode it without a second copy.
    MemoryMappedDataReader mapped(filePath);
    if (!mapped.IsValid())
    {
        SDL_Log("Failed to map image file", "STBI: cannot map %s", std::string(filePath).c_str());
        return;
    }

    int width, height, channels;
    unsigned char* img = stbi_load_from_memory(
        static_cast<const stbi_uc*>(mapped.GetData()), static_cast<int>(mapped.GetSize()),
        &width, &height, &channels, 4);
    if (!img)
    {
        SDL_Log("Failed to decode image", "STBI failed to decode %s", std::string(filePath).c_str());
        return;
    }

    desc.width = static_cast<uint32_t>(width);
    desc.height = static_cast<uint32_t>(height);
    desc.depth = 1;
    desc.arraySize = 1;
    desc.mipLevels = 1;
    desc.format = nvrhi::Format::RGBA8_UNORM;
    desc.dimension = nvrhi::TextureDimension::Texture2D;
    desc.initialState = nvrhi::ResourceStates::ShaderResource;
    desc.keepInitialState = true;

    const size_t dataSize = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
    data = std::make_unique<MemoryMappedDataReader>(img, dataSize, [](void* p){ stbi_image_free(p); });
}

bool LoadTexture(std::string_view filePath, nvrhi::TextureDesc& desc, std::unique_ptr<MemoryMappedDataReader>& data)
{
    std::filesystem::path path(filePath);
    std::string extension = path.extension().string();
    for (char& c : extension) c = (char)std::tolower(c);

    if (extension == ".dds")
    {
        LoadDDSTexture(filePath, desc, data);
        return data != nullptr;
    }
    else
    {
        LoadSTBITexture(filePath, desc, data);
        return data != nullptr;
    }

    return false;
}

void UploadTexture(nvrhi::ICommandList* cmd, nvrhi::ITexture* texture, const nvrhi::TextureDesc& desc, const void* data, size_t dataSize)
{
    const nvrhi::FormatInfo& info = nvrhi::getFormatInfo(desc.format);
    size_t offset = 0;
    for (uint32_t arraySlice = 0; arraySlice < desc.arraySize; ++arraySlice)
    {
        for (uint32_t mipLevel = 0; mipLevel < desc.mipLevels; ++mipLevel)
        {
            uint32_t mipWidth = std::max(1u, desc.width >> mipLevel);
            uint32_t mipHeight = std::max(1u, desc.height >> mipLevel);
            uint32_t mipDepth = std::max(1u, desc.depth >> mipLevel);

            uint32_t widthInBlocks = (mipWidth + info.blockSize - 1) / info.blockSize;
            uint32_t heightInBlocks = (mipHeight + info.blockSize - 1) / info.blockSize;

            size_t rowPitch = (size_t)widthInBlocks * info.bytesPerBlock;
            size_t slicePitch = (size_t)heightInBlocks * rowPitch;
            size_t subresourceSize = slicePitch * mipDepth;

            if (dataSize > 0 && offset + subresourceSize > dataSize)
            {
                SDL_LOG_ASSERT_FAIL("Texture data overflow", "[TextureLoader] Data overflow for texture at mip %u", mipLevel);
            }

            cmd->writeTexture(texture, arraySlice, mipLevel, static_cast<const uint8_t*>(data) + offset, rowPitch, slicePitch);
            offset += subresourceSize;
        }
    }
}

uint32_t ComputeDDSMipOffsets(const nvrhi::TextureDesc& desc, size_t outOffsets[srrhi::CommonConsts::MAX_MIP_COUNT])
{
    const uint32_t mipCount = std::min(desc.mipLevels, srrhi::CommonConsts::MAX_MIP_COUNT);
    const nvrhi::FormatInfo& info = nvrhi::getFormatInfo(desc.format);

    size_t offset = 0;
    for (uint32_t m = 0; m < mipCount; ++m)
    {
        outOffsets[m] = offset;

        const uint32_t mw = std::max(1u, desc.width >> m);
        const uint32_t mh = std::max(1u, desc.height >> m);
        const uint32_t blocksW = (mw + info.blockSize - 1) / info.blockSize;
        const uint32_t blocksH = (mh + info.blockSize - 1) / info.blockSize;

        offset += static_cast<size_t>(blocksW) * blocksH * info.bytesPerBlock;
    }

    // Zero out any remaining entries beyond mipCount
    for (uint32_t m = mipCount; m < srrhi::CommonConsts::MAX_MIP_COUNT; ++m)
        outOffsets[m] = 0;

    return mipCount;
}

bool ValidateDDSMipOffsets(const nvrhi::TextureDesc& desc, const size_t offsets[srrhi::CommonConsts::MAX_MIP_COUNT], size_t totalDataSize)
{
    const uint32_t mipCount = std::min(desc.mipLevels, srrhi::CommonConsts::MAX_MIP_COUNT);
    if (mipCount == 0) return true;

    const nvrhi::FormatInfo& info = nvrhi::getFormatInfo(desc.format);

    // Compute expected total size from the last mip's offset + its byte count
    const uint32_t lastMip = mipCount - 1;
    const uint32_t mw = std::max(1u, desc.width >> lastMip);
    const uint32_t mh = std::max(1u, desc.height >> lastMip);
    const uint32_t blocksW = (mw + info.blockSize - 1) / info.blockSize;
    const uint32_t blocksH = (mh + info.blockSize - 1) / info.blockSize;
    const size_t expectedSize = offsets[lastMip] + static_cast<size_t>(blocksW) * blocksH * info.bytesPerBlock;

    return expectedSize == totalDataSize;
}

// ─────────────────────────────────────────────────────────────────────────────
// Committed texture cook cache
// ─────────────────────────────────────────────────────────────────────────────

namespace
{
    constexpr uint32_t kCommittedTextureCacheMagic = 0x58545344;   // "DSTX"
    constexpr uint32_t kCommittedTextureCacheVersion = 1;
    constexpr uint32_t kCommittedTextureBandMaxBytes = 256 * 1024;
    constexpr uint32_t kCommittedTexturePlacementAlign = 512;

    struct CommittedTextureCacheHeader
    {
        uint32_t m_Magic = 0;
        uint32_t m_Version = 0;
        uint64_t m_SourceWriteTime = 0;
        uint64_t m_SourceSize = 0;
        uint32_t m_Width = 0;
        uint32_t m_Height = 0;
        uint32_t m_Depth = 0;
        uint32_t m_MipLevels = 0;
        uint32_t m_ArraySize = 0;
        uint32_t m_Format = 0;
        uint32_t m_Dimension = 0;
        uint32_t m_BandCount = 0;
        uint64_t m_DataOffset = 0;
    };

    struct TextureBandRecord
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

    struct CommittedTextureCacheInfo
    {
        std::filesystem::path m_Path;
        std::vector<TextureBandRecord> m_Bands;
    };

    struct TextureBandPlan
    {
        uint32_t m_Subresource = 0;
        uint32_t m_FirstRow = 0;
        uint32_t m_BandRows = 0;
        uint32_t m_SourceRows = 0;
        uint32_t m_SourceDepth = 0;
        uint64_t m_SourceOffset = 0;
        uint64_t m_SourceRowPitch = 0;
        uint32_t m_BandRowPitch = 0;
        uint32_t m_BandRowsInFootprint = 0;
        uint64_t m_BandOffset = 0;
        uint64_t m_BandBytes = 0;
        uint32_t m_RegionLeft = 0;
        uint32_t m_RegionTop = 0;
        uint32_t m_RegionFront = 0;
        uint32_t m_RegionRight = 0;
        uint32_t m_RegionBottom = 0;
        uint32_t m_RegionBack = 0;
    };

    std::filesystem::path GetCommittedTextureCachePath(std::string_view sourcePath)
    {
        std::filesystem::path cachePath{ std::string(sourcePath) };
        cachePath += ".dstex";
        return cachePath;
    }

    bool GetSourceFileInfo(const std::filesystem::path& sourcePath, uint64_t& outWriteTime, uint64_t& outSize)
    {
        std::error_code ec;
        outSize = static_cast<uint64_t>(std::filesystem::file_size(sourcePath, ec));
        if (ec)
            return false;
        const std::filesystem::file_time_type writeTime = std::filesystem::last_write_time(sourcePath, ec);
        if (ec)
            return false;
        outWriteTime = static_cast<uint64_t>(writeTime.time_since_epoch().count());
        return true;
    }

    bool GetSubresourceMipSlice(const nvrhi::TextureDesc& desc, uint32_t subresource,
        uint32_t& outMip, uint32_t& outSlice)
    {
        if (desc.dimension == nvrhi::TextureDimension::Texture3D)
        {
            if (subresource >= desc.mipLevels)
                return false;
            outMip = subresource;
            outSlice = 0;
            return true;
        }
        if (desc.mipLevels == 0 || desc.arraySize == 0)
            return false;
        const uint64_t totalSubresources = uint64_t(desc.mipLevels) * desc.arraySize;
        if (subresource >= totalSubresources)
            return false;
        outMip = subresource % desc.mipLevels;
        outSlice = subresource / desc.mipLevels;
        return true;
    }

    bool ValidateBandRecord(const nvrhi::TextureDesc& desc, const TextureBandRecord& band, uint64_t fileSize,
        uint64_t minimumDataOffset)
    {
        if (band.m_CompressedSize == 0 || band.m_UncompressedSize == 0 ||
            band.m_UncompressedSize > kCommittedTextureBandMaxBytes)
            return false;
        if (band.m_FileOffset < minimumDataOffset || band.m_FileOffset > fileSize ||
            band.m_CompressedSize > fileSize - band.m_FileOffset)
            return false;

        uint32_t mip = 0;
        uint32_t slice = 0;
        if (!GetSubresourceMipSlice(desc, band.m_Subresource, mip, slice))
            return false;
        const uint32_t mipWidth = std::max(1u, desc.width >> mip);
        const uint32_t mipHeight = std::max(1u, desc.height >> mip);
        const uint32_t mipDepth = desc.dimension == nvrhi::TextureDimension::Texture3D
            ? std::max(1u, desc.depth >> mip) : 1u;
        const nvrhi::FormatInfo& info = nvrhi::getFormatInfo(desc.format);
        const uint32_t roundedWidth = info.blockSize > 1
            ? ((mipWidth + info.blockSize - 1) / info.blockSize) * info.blockSize : mipWidth;
        const uint32_t roundedHeight = info.blockSize > 1
            ? ((mipHeight + info.blockSize - 1) / info.blockSize) * info.blockSize : mipHeight;
        if (band.m_RegionLeft != 0 || band.m_RegionFront != 0 ||
            band.m_RegionRight == 0 || band.m_RegionRight > roundedWidth ||
            band.m_RegionTop >= band.m_RegionBottom || band.m_RegionBottom > roundedHeight ||
            band.m_RegionBack == 0 || band.m_RegionBack > mipDepth)
            return false;
        return true;
    }

    bool TryReadCommittedTextureCache(const std::filesystem::path& cachePath, const nvrhi::TextureDesc& desc,
        uint64_t sourceWriteTime, uint64_t sourceSize, CommittedTextureCacheInfo& outInfo)
    {
        std::error_code ec;
        const uint64_t fileSize = static_cast<uint64_t>(std::filesystem::file_size(cachePath, ec));
        if (ec || fileSize < sizeof(CommittedTextureCacheHeader))
            return false;

        std::ifstream is(cachePath, std::ios::binary);
        if (!is.is_open())
            return false;

        CommittedTextureCacheHeader header{};
        is.read(reinterpret_cast<char*>(&header), sizeof(header));
        if (!is.good() || header.m_Magic != kCommittedTextureCacheMagic ||
            header.m_Version != kCommittedTextureCacheVersion ||
            header.m_SourceWriteTime != sourceWriteTime || header.m_SourceSize != sourceSize ||
            header.m_Width != desc.width || header.m_Height != desc.height || header.m_Depth != desc.depth ||
            header.m_MipLevels != desc.mipLevels || header.m_ArraySize != desc.arraySize ||
            header.m_Format != static_cast<uint32_t>(desc.format) ||
            header.m_Dimension != static_cast<uint32_t>(desc.dimension) ||
            header.m_BandCount == 0 || header.m_BandCount > (1u << 24))
            return false;

        const uint64_t expectedTableEnd = sizeof(header) + uint64_t(header.m_BandCount) * sizeof(TextureBandRecord);
        if (header.m_DataOffset < expectedTableEnd || header.m_DataOffset > fileSize)
            return false;

        std::vector<TextureBandRecord> bands(header.m_BandCount);
        is.read(reinterpret_cast<char*>(bands.data()), std::streamsize(bands.size() * sizeof(TextureBandRecord)));
        if (!is.good())
            return false;

        for (const TextureBandRecord& band : bands)
        {
            if (!ValidateBandRecord(desc, band, fileSize, header.m_DataOffset))
                return false;
        }

        outInfo.m_Path = cachePath;
        outInfo.m_Bands = std::move(bands);
        return true;
    }

    bool CookCommittedTextureCache(const std::filesystem::path& cachePath, const nvrhi::TextureDesc& desc,
        const void* sourceData, size_t sourceDataSize, GraphicRHI& rhi,
        uint64_t sourceWriteTime, uint64_t sourceSize, CommittedTextureCacheInfo& outInfo)
    {
        if (!sourceData || sourceDataSize == 0 || desc.format == nvrhi::Format::UNKNOWN ||
            desc.mipLevels == 0 || desc.width == 0 || desc.height == 0)
            return false;
        if (desc.dimension == nvrhi::TextureDimension::Texture3D && desc.arraySize != 1)
            return false;

        std::vector<TextureBandPlan> plans;
        const uint32_t sliceCount = desc.dimension == nvrhi::TextureDimension::Texture3D ? 1u : desc.arraySize;
        uint64_t sourceOffset = 0;
        const uint8_t* sourceBytes = static_cast<const uint8_t*>(sourceData);

        for (uint32_t slice = 0; slice < sliceCount; ++slice)
        {
            for (uint32_t mip = 0; mip < desc.mipLevels; ++mip)
            {
                const uint32_t subresource = desc.dimension == nvrhi::TextureDimension::Texture3D
                    ? mip : mip + desc.mipLevels * slice;
                std::vector<TextureCopyFootprint> footprints;
                uint64_t totalBytes = 0;
                if (!rhi.GetTextureCopyableFootprints(desc, subresource, 1, footprints, totalBytes) ||
                    footprints.size() != 1)
                    return false;
                const TextureCopyFootprint& footprint = footprints[0];
                if (footprint.m_RowSize == 0 || footprint.m_NumRows == 0 || footprint.m_Width == 0 ||
                    footprint.m_Height == 0 || footprint.m_Depth == 0)
                    return false;

                const uint64_t sourceSlicePitch = footprint.m_RowSize * footprint.m_NumRows;
                const uint64_t subresourceBytes = sourceSlicePitch * footprint.m_Depth;
                if (sourceOffset > sourceDataSize || subresourceBytes > sourceDataSize - sourceOffset)
                    return false;

                const uint32_t blockHeight = std::max(1u, footprint.m_Height / footprint.m_NumRows);
                uint32_t rowsPerBand = footprint.m_NumRows;
                if (footprint.m_Depth <= 1)
                {
                    const uint32_t usable = kCommittedTextureBandMaxBytes > kCommittedTexturePlacementAlign
                        ? kCommittedTextureBandMaxBytes - kCommittedTexturePlacementAlign : 1;
                    rowsPerBand = std::max(1u, usable / std::max(1u, footprint.m_RowPitch));
                    rowsPerBand = std::min(rowsPerBand, footprint.m_NumRows);
                }

                for (uint32_t firstRow = 0; firstRow < footprint.m_NumRows; )
                {
                    uint32_t bandRows = std::min(rowsPerBand, footprint.m_NumRows - firstRow);
                    TextureBandPlan plan{};
                    std::vector<TextureCopyFootprint> bandFootprints;
                    uint64_t bandTotalBytes = 0;
                    for (;;)
                    {
                        plan = TextureBandPlan{};
                        plan.m_Subresource = subresource;
                        plan.m_FirstRow = firstRow;
                        plan.m_BandRows = bandRows;
                        plan.m_SourceRows = footprint.m_NumRows;
                        plan.m_SourceDepth = footprint.m_Depth;
                        plan.m_SourceOffset = sourceOffset;
                        plan.m_SourceRowPitch = footprint.m_RowSize;
                        plan.m_RegionLeft = 0;
                        plan.m_RegionTop = firstRow * blockHeight;
                        plan.m_RegionFront = 0;
                        plan.m_RegionRight = footprint.m_Width;
                        plan.m_RegionBottom = (firstRow + bandRows) * blockHeight;
                        plan.m_RegionBack = footprint.m_Depth;

                        nvrhi::TextureDesc bandDesc = desc;
                        bandDesc.width = footprint.m_Width;
                        bandDesc.height = plan.m_RegionBottom - plan.m_RegionTop;
                        bandDesc.depth = footprint.m_Depth;
                        bandDesc.arraySize = 1;
                        bandDesc.mipLevels = 1;
                        if (desc.dimension == nvrhi::TextureDimension::Texture3D)
                            bandDesc.dimension = nvrhi::TextureDimension::Texture3D;
                        else if (desc.dimension == nvrhi::TextureDimension::Texture1D ||
                            desc.dimension == nvrhi::TextureDimension::Texture1DArray)
                            bandDesc.dimension = nvrhi::TextureDimension::Texture1D;
                        else
                            bandDesc.dimension = nvrhi::TextureDimension::Texture2D;

                        bandFootprints.clear();
                        if (!rhi.GetTextureCopyableFootprints(bandDesc, 0, 1, bandFootprints, bandTotalBytes) ||
                            bandFootprints.size() != 1)
                            return false;
                        const TextureCopyFootprint& bandFootprint = bandFootprints[0];
                        if (bandTotalBytes <= kCommittedTextureBandMaxBytes)
                        {
                            plan.m_BandRowPitch = bandFootprint.m_RowPitch;
                            plan.m_BandRowsInFootprint = bandFootprint.m_NumRows;
                            plan.m_BandOffset = bandFootprint.m_Offset;
                            plan.m_BandBytes = bandTotalBytes;
                            break;
                        }
                        if (footprint.m_Depth > 1 || bandRows == 1)
                            return false;
                        bandRows = std::max(1u, bandRows / 2);
                    }

                    SDL_assert(plan.m_BandRowsInFootprint == plan.m_BandRows);
                    SDL_assert(plan.m_BandOffset == 0);
                    plans.push_back(plan);
                    firstRow += bandRows;
                }

                sourceOffset += subresourceBytes;
            }
        }

        if (plans.empty())
            return false;

        std::filesystem::path tempPath = cachePath;
        tempPath += ".tmp";
        std::ofstream os(tempPath, std::ios::binary | std::ios::trunc);
        if (!os.is_open())
            return false;

        CommittedTextureCacheHeader header{};
        header.m_Magic = kCommittedTextureCacheMagic;
        header.m_Version = kCommittedTextureCacheVersion;
        header.m_SourceWriteTime = sourceWriteTime;
        header.m_SourceSize = sourceSize;
        header.m_Width = desc.width;
        header.m_Height = desc.height;
        header.m_Depth = desc.depth;
        header.m_MipLevels = desc.mipLevels;
        header.m_ArraySize = desc.arraySize;
        header.m_Format = static_cast<uint32_t>(desc.format);
        header.m_Dimension = static_cast<uint32_t>(desc.dimension);
        header.m_BandCount = static_cast<uint32_t>(plans.size());
        header.m_DataOffset = sizeof(header) + uint64_t(plans.size()) * sizeof(TextureBandRecord);

        std::vector<TextureBandRecord> bands(plans.size());
        os.seekp(static_cast<std::streamoff>(header.m_DataOffset), std::ios_base::beg);
        uint64_t fileCursor = header.m_DataOffset;
        std::vector<uint8_t> rawBand;
        std::vector<uint8_t> compressedBand;
        for (size_t i = 0; i < plans.size(); ++i)
        {
            const TextureBandPlan& plan = plans[i];
            rawBand.assign(static_cast<size_t>(plan.m_BandBytes), 0);
            const uint8_t* sourceBase = sourceBytes + plan.m_SourceOffset;
            const uint64_t sourceSlicePitch = plan.m_SourceRowPitch * plan.m_SourceRows;
            uint8_t* destinationBase = rawBand.data() + plan.m_BandOffset;
            const uint64_t destinationSlicePitch = uint64_t(plan.m_BandRowPitch) * plan.m_BandRowsInFootprint;
            for (uint32_t depth = 0; depth < plan.m_SourceDepth; ++depth)
            {
                for (uint32_t row = 0; row < plan.m_BandRows; ++row)
                {
                    memcpy(destinationBase + depth * destinationSlicePitch + row * plan.m_BandRowPitch,
                        sourceBase + depth * sourceSlicePitch + (plan.m_FirstRow + row) * plan.m_SourceRowPitch,
                        static_cast<size_t>(plan.m_SourceRowPitch));
                }
            }

            if (!DirectStorage::CompressGDeflate(rawBand.data(), rawBand.size(), compressedBand))
            {
                os.close();
                std::error_code removeError;
                std::filesystem::remove(tempPath, removeError);
                return false;
            }

            TextureBandRecord& band = bands[i];
            band.m_FileOffset = fileCursor;
            band.m_CompressedSize = static_cast<uint32_t>(compressedBand.size());
            band.m_UncompressedSize = static_cast<uint32_t>(rawBand.size());
            band.m_Subresource = plan.m_Subresource;
            band.m_RegionLeft = plan.m_RegionLeft;
            band.m_RegionTop = plan.m_RegionTop;
            band.m_RegionFront = plan.m_RegionFront;
            band.m_RegionRight = plan.m_RegionRight;
            band.m_RegionBottom = plan.m_RegionBottom;
            band.m_RegionBack = plan.m_RegionBack;

            os.write(reinterpret_cast<const char*>(compressedBand.data()),
                std::streamsize(compressedBand.size()));
            if (!os.good())
            {
                os.close();
                std::error_code removeError;
                std::filesystem::remove(tempPath, removeError);
                return false;
            }
            fileCursor += compressedBand.size();
        }

        os.seekp(0, std::ios_base::beg);
        os.write(reinterpret_cast<const char*>(&header), sizeof(header));
        os.write(reinterpret_cast<const char*>(bands.data()),
            std::streamsize(bands.size() * sizeof(TextureBandRecord)));
        if (!os.good())
        {
            os.close();
            std::error_code removeError;
            std::filesystem::remove(tempPath, removeError);
            return false;
        }
        os.close();

        std::error_code ec;
        std::filesystem::remove(cachePath, ec);
        ec.clear();
        std::filesystem::rename(tempPath, cachePath, ec);
        if (ec)
        {
            SDL_Log("[TextureCache] Failed to publish %s: %s", cachePath.string().c_str(), ec.message().c_str());
            std::filesystem::remove(tempPath, ec);
            return false;
        }

        outInfo.m_Path = cachePath;
        outInfo.m_Bands = std::move(bands);
        return true;
    }

    bool EnsureCommittedTextureCache(const std::filesystem::path& sourcePath, const nvrhi::TextureDesc& desc,
        const void* sourceData, size_t sourceDataSize, GraphicRHI& rhi, CommittedTextureCacheInfo& outInfo)
    {
        uint64_t sourceWriteTime = 0;
        uint64_t sourceSize = 0;
        if (!GetSourceFileInfo(sourcePath, sourceWriteTime, sourceSize))
            return false;

        const std::filesystem::path cachePath = GetCommittedTextureCachePath(sourcePath.string());
        if (TryReadCommittedTextureCache(cachePath, desc, sourceWriteTime, sourceSize, outInfo))
            return true;

        return CookCommittedTextureCache(cachePath, desc, sourceData, sourceDataSize, rhi,
            sourceWriteTime, sourceSize, outInfo);
    }

    // ─────────────────────────────────────────────────────────────────────────────
    // Tiled streaming texture cook cache
    // ─────────────────────────────────────────────────────────────────────────────

    constexpr uint32_t kTiledTextureCacheMagic = 0x54545344;   // "DSTT"
    constexpr uint32_t kTiledTextureCacheVersion = 1;
    constexpr uint32_t kTiledTextureDataAlignment = 16;
    constexpr uint32_t kTiledStandardTileBytes = 64 * 1024;
    constexpr uint32_t kTiledPackedBandMaxBytes = 256 * 1024;

    struct TiledTextureCacheHeader
    {
        uint32_t m_Magic = 0;
        uint32_t m_Version = 0;
        uint64_t m_SourceWriteTime = 0;
        uint64_t m_SourceSize = 0;
        uint32_t m_Width = 0;
        uint32_t m_Height = 0;
        uint32_t m_Depth = 0;
        uint32_t m_MipLevels = 0;
        uint32_t m_ArraySize = 0;
        uint32_t m_Format = 0;
        uint32_t m_Dimension = 0;
        uint32_t m_TileShapeWidth = 0;
        uint32_t m_TileShapeHeight = 0;
        uint32_t m_TileShapeDepth = 0;
        uint32_t m_NumStandardMips = 0;
        uint32_t m_NumPackedMips = 0;
        uint32_t m_NumTilesForPackedMips = 0;
        uint32_t m_StartTileIndexInOverallResource = 0;
        uint32_t m_NumTiles = 0;
        uint32_t m_StandardTileCount = 0;
        uint32_t m_PackedRecordCount = 0;
        uint64_t m_DataOffset = 0;
    };

    struct TiledTextureExpectedTile
    {
        uint32_t m_Mip = 0;
        uint32_t m_TileX = 0;
        uint32_t m_TileY = 0;
    };

    struct TiledTextureCacheData
    {
        std::filesystem::path m_Path;
        nvrhi::TextureDesc m_Desc;
        nvrhi::TileShape m_TileShape;
        nvrhi::PackedMipDesc m_PackedMipDesc;
        std::vector<TiledTextureTileRecord> m_Tiles;
        std::vector<TiledTexturePackedRecord> m_PackedRecords;
    };

    std::filesystem::path GetTiledTextureCachePath(std::string_view sourcePath)
    {
        std::filesystem::path cachePath{ std::string(sourcePath) };
        cachePath += ".dstile";
        return cachePath;
    }

    uint64_t AlignUp(uint64_t value, uint64_t alignment)
    {
        return (value + alignment - 1) / alignment * alignment;
    }

    bool BuildExpectedStandardTiles(const nvrhi::PackedMipDesc& packedMipDesc,
        const std::array<nvrhi::SubresourceTiling, 16>& tilings,
        std::vector<TiledTextureExpectedTile>& outTiles)
    {
        outTiles.clear();
        if (packedMipDesc.numStandardMips > tilings.size())
            return false;
        for (uint32_t mip = 0; mip < packedMipDesc.numStandardMips; ++mip)
        {
            const nvrhi::SubresourceTiling& tiling = tilings[mip];
            if (tiling.widthInTiles == 0 || tiling.heightInTiles == 0 ||
                tiling.widthInTiles > 4096 || tiling.heightInTiles > 4096)
                return false;
            for (uint32_t y = 0; y < tiling.heightInTiles; ++y)
            {
                for (uint32_t x = 0; x < tiling.widthInTiles; ++x)
                    outTiles.push_back(TiledTextureExpectedTile{ mip, x, y });
            }
        }
        return !outTiles.empty();
    }

    bool ExtractStandardTile(const nvrhi::TextureDesc& desc, const nvrhi::TileShape& tileShape,
        const uint8_t* sourceBase, size_t sourceDataSize, const size_t* mipDataOffsets,
        uint32_t mip, uint32_t tileX, uint32_t tileY, std::vector<uint8_t>& outTile)
    {
        if (mip >= desc.mipLevels || mip >= srrhi::CommonConsts::MAX_MIP_COUNT)
            return false;
        const nvrhi::FormatInfo& info = nvrhi::getFormatInfo(desc.format);
        const uint32_t mipWidth = std::max(1u, desc.width >> mip);
        const uint32_t mipHeight = std::max(1u, desc.height >> mip);
        const uint32_t blocksW = (mipWidth + info.blockSize - 1) / info.blockSize;
        const uint32_t blocksH = (mipHeight + info.blockSize - 1) / info.blockSize;
        const uint32_t mipRowPitch = blocksW * info.bytesPerBlock;
        const uint64_t mipBytes = uint64_t(mipRowPitch) * blocksH;
        const size_t mipOffset = mipDataOffsets[mip];
        if (mipOffset > sourceDataSize || mipBytes > sourceDataSize - mipOffset)
            return false;

        const uint32_t tileBlocksW = (tileShape.widthInTexels + info.blockSize - 1) / info.blockSize;
        const uint32_t tileBlocksH = (tileShape.heightInTexels + info.blockSize - 1) / info.blockSize;
        const uint32_t tileRowPitch = tileBlocksW * info.bytesPerBlock;
        const uint32_t tileBytes = tileRowPitch * tileBlocksH;
        if (tileBytes != kTiledStandardTileBytes)
            return false;

        const uint32_t srcBlockX = tileX * tileBlocksW;
        const uint32_t srcBlockY = tileY * tileBlocksH;
        if (srcBlockX >= blocksW || srcBlockY >= blocksH)
            return false;
        const uint32_t validBlocksW = std::min(tileBlocksW, blocksW - srcBlockX);
        const uint32_t validBlocksH = std::min(tileBlocksH, blocksH - srcBlockY);

        outTile.assign(tileBytes, 0);
        const uint8_t* mipBase = sourceBase + mipOffset;
        for (uint32_t row = 0; row < validBlocksH; ++row)
        {
            const uint8_t* sourceRow = mipBase + (srcBlockY + row) * mipRowPitch + srcBlockX * info.bytesPerBlock;
            memcpy(outTile.data() + row * tileRowPitch, sourceRow, size_t(validBlocksW) * info.bytesPerBlock);
        }
        return true;
    }

    bool TryReadTiledTextureCache(const std::filesystem::path& cachePath, const nvrhi::TextureDesc& desc,
        const nvrhi::TileShape& tileShape, const nvrhi::PackedMipDesc& packedMipDesc,
        const std::array<nvrhi::SubresourceTiling, 16>& tilings, uint32_t numTiles,
        uint64_t sourceWriteTime, uint64_t sourceSize, TiledTextureCacheData& outInfo)
    {
        std::error_code ec;
        const uint64_t fileSize = static_cast<uint64_t>(std::filesystem::file_size(cachePath, ec));
        if (ec || fileSize < sizeof(TiledTextureCacheHeader))
            return false;

        std::ifstream is(cachePath, std::ios::binary);
        if (!is.is_open())
            return false;

        TiledTextureCacheHeader header{};
        is.read(reinterpret_cast<char*>(&header), sizeof(header));
        if (!is.good() || header.m_Magic != kTiledTextureCacheMagic ||
            header.m_Version != kTiledTextureCacheVersion ||
            header.m_SourceWriteTime != sourceWriteTime || header.m_SourceSize != sourceSize ||
            header.m_Width != desc.width || header.m_Height != desc.height || header.m_Depth != desc.depth ||
            header.m_MipLevels != desc.mipLevels || header.m_ArraySize != desc.arraySize ||
            header.m_Format != static_cast<uint32_t>(desc.format) ||
            header.m_Dimension != static_cast<uint32_t>(desc.dimension) ||
            header.m_TileShapeWidth != tileShape.widthInTexels ||
            header.m_TileShapeHeight != tileShape.heightInTexels ||
            header.m_TileShapeDepth != tileShape.depthInTexels ||
            header.m_NumStandardMips != packedMipDesc.numStandardMips ||
            header.m_NumPackedMips != packedMipDesc.numPackedMips ||
            header.m_NumTilesForPackedMips != packedMipDesc.numTilesForPackedMips ||
            header.m_StartTileIndexInOverallResource != packedMipDesc.startTileIndexInOverallResource ||
            header.m_NumTiles != numTiles || header.m_StandardTileCount == 0 ||
            header.m_PackedRecordCount != packedMipDesc.numPackedMips)
            return false;

        std::vector<TiledTextureExpectedTile> expectedTiles;
        if (!BuildExpectedStandardTiles(packedMipDesc, tilings, expectedTiles) ||
            header.m_StandardTileCount != expectedTiles.size())
            return false;

        const uint64_t tableBytes = uint64_t(header.m_StandardTileCount) * sizeof(TiledTextureTileRecord) +
            uint64_t(header.m_PackedRecordCount) * sizeof(TiledTexturePackedRecord);
        const uint64_t expectedTableEnd = sizeof(header) + tableBytes;
        if (header.m_DataOffset < expectedTableEnd || header.m_DataOffset > fileSize)
            return false;

        std::vector<TiledTextureTileRecord> tiles(header.m_StandardTileCount);
        is.read(reinterpret_cast<char*>(tiles.data()), std::streamsize(tiles.size() * sizeof(TiledTextureTileRecord)));
        std::vector<TiledTexturePackedRecord> packed(header.m_PackedRecordCount);
        if (!packed.empty())
            is.read(reinterpret_cast<char*>(packed.data()), std::streamsize(packed.size() * sizeof(TiledTexturePackedRecord)));
        if (!is.good())
            return false;

        for (size_t i = 0; i < tiles.size(); ++i)
        {
            const TiledTextureTileRecord& record = tiles[i];
            if (record.m_MipLevel != expectedTiles[i].m_Mip || record.m_TileX != expectedTiles[i].m_TileX ||
                record.m_TileY != expectedTiles[i].m_TileY ||
                record.m_CompressedSize == 0 || record.m_UncompressedSize != kTiledStandardTileBytes ||
                (record.m_FileOffset % kTiledTextureDataAlignment) != 0 ||
                record.m_FileOffset < header.m_DataOffset || record.m_FileOffset > fileSize ||
                record.m_CompressedSize > fileSize - record.m_FileOffset)
                return false;
        }

        const nvrhi::FormatInfo& info = nvrhi::getFormatInfo(desc.format);
        for (uint32_t i = 0; i < packed.size(); ++i)
        {
            const TiledTexturePackedRecord& record = packed[i];
            const uint32_t expectedMip = packedMipDesc.numStandardMips + i;
            if (expectedMip >= desc.mipLevels || record.m_Subresource != expectedMip)
                return false;
            const uint32_t mipWidth = std::max(1u, desc.width >> expectedMip);
            const uint32_t mipHeight = std::max(1u, desc.height >> expectedMip);
            const uint32_t roundedWidth = info.blockSize > 1
                ? ((mipWidth + info.blockSize - 1) / info.blockSize) * info.blockSize : mipWidth;
            const uint32_t roundedHeight = info.blockSize > 1
                ? ((mipHeight + info.blockSize - 1) / info.blockSize) * info.blockSize : mipHeight;
            if (record.m_CompressedSize == 0 || record.m_UncompressedSize == 0 ||
                record.m_UncompressedSize > kTiledPackedBandMaxBytes ||
                (record.m_FileOffset % kTiledTextureDataAlignment) != 0 ||
                record.m_FileOffset < header.m_DataOffset || record.m_FileOffset > fileSize ||
                record.m_CompressedSize > fileSize - record.m_FileOffset ||
                record.m_RegionLeft != 0 || record.m_RegionTop != 0 || record.m_RegionFront != 0 ||
                record.m_RegionRight == 0 || record.m_RegionRight > roundedWidth ||
                record.m_RegionBottom == 0 || record.m_RegionBottom > roundedHeight ||
                record.m_RegionBack != 1)
                return false;
        }

        outInfo.m_Path = cachePath;
        outInfo.m_Desc = desc;
        outInfo.m_TileShape = tileShape;
        outInfo.m_PackedMipDesc = packedMipDesc;
        outInfo.m_Tiles = std::move(tiles);
        outInfo.m_PackedRecords = std::move(packed);
        return true;
    }

    bool CookTiledTextureCache(const std::filesystem::path& cachePath, const nvrhi::TextureDesc& desc,
        const void* sourceData, size_t sourceDataSize, const size_t* mipDataOffsets,
        const nvrhi::TileShape& tileShape, const nvrhi::PackedMipDesc& packedMipDesc,
        const std::array<nvrhi::SubresourceTiling, 16>& tilings, uint32_t numTiles, GraphicRHI& rhi,
        uint64_t sourceWriteTime, uint64_t sourceSize, TiledTextureCacheData& outInfo)
    {
        if (!sourceData || sourceDataSize == 0 || desc.format == nvrhi::Format::UNKNOWN ||
            desc.mipLevels == 0 || desc.width == 0 || desc.height == 0 ||
            desc.dimension != nvrhi::TextureDimension::Texture2D || desc.arraySize != 1)
            return false;

        std::vector<TiledTextureExpectedTile> tilePlans;
        if (!BuildExpectedStandardTiles(packedMipDesc, tilings, tilePlans))
            return false;

        const nvrhi::FormatInfo& info = nvrhi::getFormatInfo(desc.format);
        const uint32_t tileBlocksW = (tileShape.widthInTexels + info.blockSize - 1) / info.blockSize;
        const uint32_t tileBlocksH = (tileShape.heightInTexels + info.blockSize - 1) / info.blockSize;
        if (uint64_t(tileBlocksW) * info.bytesPerBlock * tileBlocksH != kTiledStandardTileBytes)
            return false;
        if (tilePlans.size() > (1u << 20))
            return false;

        const uint8_t* sourceBase = static_cast<const uint8_t*>(sourceData);
        std::vector<std::vector<uint8_t>> compressedTiles(tilePlans.size());
        std::atomic<bool> bFailed{ false };
        ParallelFor(static_cast<uint32_t>(tilePlans.size()), [&](uint32_t index)
        {
            if (bFailed.load(std::memory_order_relaxed))
                return;
            const TiledTextureExpectedTile& plan = tilePlans[index];
            std::vector<uint8_t> rawTile;
            if (!ExtractStandardTile(desc, tileShape, sourceBase, sourceDataSize, mipDataOffsets,
                plan.m_Mip, plan.m_TileX, plan.m_TileY, rawTile) ||
                !DirectStorage::CompressGDeflate(rawTile.data(), rawTile.size(), compressedTiles[index]))
            {
                bFailed.store(true, std::memory_order_relaxed);
            }
        });
        if (bFailed.load())
            return false;

        struct PackedPlan
        {
            TiledTexturePackedRecord m_Record;
            std::vector<uint8_t> m_Compressed;
        };
        std::vector<PackedPlan> packedPlans;
        packedPlans.reserve(packedMipDesc.numPackedMips);
        for (uint32_t i = 0; i < packedMipDesc.numPackedMips; ++i)
        {
            const uint32_t mip = packedMipDesc.numStandardMips + i;
            if (mip >= desc.mipLevels || mip >= srrhi::CommonConsts::MAX_MIP_COUNT)
                return false;

            std::vector<TextureCopyFootprint> footprints;
            uint64_t totalBytes = 0;
            if (!rhi.GetTextureCopyableFootprints(desc, mip, 1, footprints, totalBytes) ||
                footprints.size() != 1)
                return false;
            const TextureCopyFootprint& footprint = footprints[0];
            if (footprint.m_RowSize == 0 || footprint.m_NumRows == 0 || footprint.m_Width == 0 ||
                footprint.m_Height == 0 || footprint.m_Depth != 1)
                return false;

            const uint64_t sourceBytes = uint64_t(footprint.m_RowSize) * footprint.m_NumRows;
            const size_t sourceOffset = mipDataOffsets[mip];
            if (sourceOffset > sourceDataSize || sourceBytes > sourceDataSize - sourceOffset)
                return false;

            nvrhi::TextureDesc bandDesc = desc;
            bandDesc.width = footprint.m_Width;
            bandDesc.height = footprint.m_Height;
            bandDesc.depth = footprint.m_Depth;
            bandDesc.mipLevels = 1;
            bandDesc.arraySize = 1;
            bandDesc.dimension = nvrhi::TextureDimension::Texture2D;
            std::vector<TextureCopyFootprint> bandFootprints;
            uint64_t bandTotalBytes = 0;
            if (!rhi.GetTextureCopyableFootprints(bandDesc, 0, 1, bandFootprints, bandTotalBytes) ||
                bandFootprints.size() != 1)
                return false;
            const TextureCopyFootprint& bandFootprint = bandFootprints[0];
            if (bandFootprint.m_NumRows != footprint.m_NumRows ||
                bandTotalBytes == 0 || bandTotalBytes > kTiledPackedBandMaxBytes)
                return false;

            std::vector<uint8_t> rawBand(static_cast<size_t>(bandTotalBytes), 0);
            const uint8_t* sourceMip = sourceBase + sourceOffset;
            for (uint32_t row = 0; row < footprint.m_NumRows; ++row)
            {
                memcpy(rawBand.data() + size_t(row) * bandFootprint.m_RowPitch,
                    sourceMip + size_t(row) * footprint.m_RowSize, footprint.m_RowSize);
            }

            PackedPlan plan;
            plan.m_Record.m_UncompressedSize = static_cast<uint32_t>(rawBand.size());
            plan.m_Record.m_Subresource = mip;
            plan.m_Record.m_RegionRight = footprint.m_Width;
            plan.m_Record.m_RegionBottom = footprint.m_Height;
            plan.m_Record.m_RegionBack = footprint.m_Depth;
            if (!DirectStorage::CompressGDeflate(rawBand.data(), rawBand.size(), plan.m_Compressed))
                return false;
            plan.m_Record.m_CompressedSize = static_cast<uint32_t>(plan.m_Compressed.size());
            packedPlans.push_back(std::move(plan));
        }

        const uint64_t headerSize = sizeof(TiledTextureCacheHeader);
        const uint64_t tileTableSize = uint64_t(tilePlans.size()) * sizeof(TiledTextureTileRecord);
        const uint64_t packedTableSize = uint64_t(packedPlans.size()) * sizeof(TiledTexturePackedRecord);
        const uint64_t dataStart = AlignUp(headerSize + tileTableSize + packedTableSize, kTiledTextureDataAlignment);

        std::vector<TiledTextureTileRecord> tileRecords(tilePlans.size());
        uint64_t cursor = dataStart;
        for (size_t i = 0; i < tilePlans.size(); ++i)
        {
            const uint64_t offset = AlignUp(cursor, kTiledTextureDataAlignment);
            TiledTextureTileRecord& record = tileRecords[i];
            record.m_FileOffset = offset;
            record.m_CompressedSize = static_cast<uint32_t>(compressedTiles[i].size());
            record.m_UncompressedSize = kTiledStandardTileBytes;
            record.m_MipLevel = tilePlans[i].m_Mip;
            record.m_TileX = tilePlans[i].m_TileX;
            record.m_TileY = tilePlans[i].m_TileY;
            cursor = offset + compressedTiles[i].size();
        }

        std::vector<TiledTexturePackedRecord> packedRecords;
        packedRecords.reserve(packedPlans.size());
        for (PackedPlan& plan : packedPlans)
        {
            const uint64_t offset = AlignUp(cursor, kTiledTextureDataAlignment);
            plan.m_Record.m_FileOffset = offset;
            cursor = offset + plan.m_Compressed.size();
            packedRecords.push_back(plan.m_Record);
        }

        TiledTextureCacheHeader header{};
        header.m_Magic = kTiledTextureCacheMagic;
        header.m_Version = kTiledTextureCacheVersion;
        header.m_SourceWriteTime = sourceWriteTime;
        header.m_SourceSize = sourceSize;
        header.m_Width = desc.width;
        header.m_Height = desc.height;
        header.m_Depth = desc.depth;
        header.m_MipLevels = desc.mipLevels;
        header.m_ArraySize = desc.arraySize;
        header.m_Format = static_cast<uint32_t>(desc.format);
        header.m_Dimension = static_cast<uint32_t>(desc.dimension);
        header.m_TileShapeWidth = tileShape.widthInTexels;
        header.m_TileShapeHeight = tileShape.heightInTexels;
        header.m_TileShapeDepth = tileShape.depthInTexels;
        header.m_NumStandardMips = packedMipDesc.numStandardMips;
        header.m_NumPackedMips = packedMipDesc.numPackedMips;
        header.m_NumTilesForPackedMips = packedMipDesc.numTilesForPackedMips;
        header.m_StartTileIndexInOverallResource = packedMipDesc.startTileIndexInOverallResource;
        header.m_NumTiles = numTiles;
        header.m_StandardTileCount = static_cast<uint32_t>(tileRecords.size());
        header.m_PackedRecordCount = static_cast<uint32_t>(packedRecords.size());
        header.m_DataOffset = dataStart;

        std::filesystem::path tempPath = cachePath;
        tempPath += ".tmp";
        std::ofstream os(tempPath, std::ios::binary | std::ios::trunc);
        if (!os.is_open())
            return false;

        os.write(reinterpret_cast<const char*>(&header), sizeof(header));
        os.write(reinterpret_cast<const char*>(tileRecords.data()),
            std::streamsize(tileRecords.size() * sizeof(TiledTextureTileRecord)));
        if (!packedRecords.empty())
            os.write(reinterpret_cast<const char*>(packedRecords.data()),
                std::streamsize(packedRecords.size() * sizeof(TiledTexturePackedRecord)));
        if (!os.good())
        {
            os.close();
            std::error_code removeError;
            std::filesystem::remove(tempPath, removeError);
            return false;
        }

        for (size_t i = 0; i < tileRecords.size(); ++i)
        {
            os.seekp(static_cast<std::streamoff>(tileRecords[i].m_FileOffset), std::ios_base::beg);
            os.write(reinterpret_cast<const char*>(compressedTiles[i].data()),
                std::streamsize(compressedTiles[i].size()));
            if (!os.good())
            {
                os.close();
                std::error_code removeError;
                std::filesystem::remove(tempPath, removeError);
                return false;
            }
        }
        for (size_t i = 0; i < packedPlans.size(); ++i)
        {
            os.seekp(static_cast<std::streamoff>(packedRecords[i].m_FileOffset), std::ios_base::beg);
            os.write(reinterpret_cast<const char*>(packedPlans[i].m_Compressed.data()),
                std::streamsize(packedPlans[i].m_Compressed.size()));
            if (!os.good())
            {
                os.close();
                std::error_code removeError;
                std::filesystem::remove(tempPath, removeError);
                return false;
            }
        }
        os.close();

        std::error_code ec;
        std::filesystem::remove(cachePath, ec);
        ec.clear();
        std::filesystem::rename(tempPath, cachePath, ec);
        if (ec)
        {
            SDL_Log("[TextureCache] Failed to publish %s: %s", cachePath.string().c_str(), ec.message().c_str());
            std::filesystem::remove(tempPath, ec);
            return false;
        }

        outInfo.m_Path = cachePath;
        outInfo.m_Desc = desc;
        outInfo.m_TileShape = tileShape;
        outInfo.m_PackedMipDesc = packedMipDesc;
        outInfo.m_Tiles = std::move(tileRecords);
        outInfo.m_PackedRecords = std::move(packedRecords);
        return true;
    }
}

TiledTextureCache::TiledTextureCache() = default;
TiledTextureCache::~TiledTextureCache() = default;

uint32_t TiledTextureCache::GetOrOpenFile(DirectStorage& directStorage)
{
    if (m_FileHandle == 0)
        m_FileHandle = directStorage.OpenFile(m_Path);
    return m_FileHandle;
}

void TiledTextureCache::CloseFile(DirectStorage& directStorage)
{
    if (m_FileHandle != 0)
    {
        directStorage.CloseFile(m_FileHandle);
        m_FileHandle = 0;
    }
}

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
    bool& outCooked)
{
    outCooked = false;
    uint64_t sourceWriteTime = 0;
    uint64_t sourceSize = 0;
    if (!GetSourceFileInfo(sourcePath, sourceWriteTime, sourceSize))
        return nullptr;

    const uint32_t numTiles = packedMipDesc.startTileIndexInOverallResource + packedMipDesc.numTilesForPackedMips;
    const std::filesystem::path cachePath = GetTiledTextureCachePath(sourcePath.string());
    TiledTextureCacheData data;
    if (!TryReadTiledTextureCache(cachePath, desc, tileShape, packedMipDesc, subresourceTilings, numTiles,
        sourceWriteTime, sourceSize, data))
    {
        if (!CookTiledTextureCache(cachePath, desc, sourceData, sourceDataSize, mipDataOffsets, tileShape,
            packedMipDesc, subresourceTilings, numTiles, rhi, sourceWriteTime, sourceSize, data))
            return nullptr;
        outCooked = true;
    }

    std::shared_ptr<TiledTextureCache> cache = std::make_shared<TiledTextureCache>();
    cache->m_Path = std::move(data.m_Path);
    cache->m_Desc = data.m_Desc;
    cache->m_TileShape = data.m_TileShape;
    cache->m_PackedMipDesc = data.m_PackedMipDesc;
    cache->m_Tiles = std::move(data.m_Tiles);
    cache->m_PackedRecords = std::move(data.m_PackedRecords);
    cache->m_bValid = true;
    return cache;
}

struct CommittedTextureLoader::Impl
{
    struct PreparedTexture
    {
        nvrhi::TextureHandle m_Handle;
        nvrhi::TextureDesc m_Desc;
        std::unique_ptr<MemoryMappedDataReader> m_SourceData;
        bool m_bFailed = false;
    };

    struct PendingBatch
    {
        uint32_t m_BatchId = 0;
        DirectStorage::FileHandle m_File = DirectStorage::kInvalidFile;
        size_t m_TextureIndex = 0;
    };

    GraphicRHI& m_Rhi;
    DirectStorage& m_DirectStorage;
    nvrhi::ICommandList* m_CommandList = nullptr;
    std::vector<PreparedTexture> m_Prepared;
    std::vector<PendingBatch> m_Pending;
    uint32_t m_TextureCount = 0;
    uint32_t m_BandCount = 0;
    uint64_t m_CompressedBytes = 0;
    uint64_t m_UncompressedBytes = 0;
    uint64_t m_BeginTicks = 0;
    bool m_bFinished = false;

    Impl(GraphicRHI& rhi, DirectStorage& directStorage, nvrhi::ICommandList* commandList)
        : m_Rhi(rhi)
        , m_DirectStorage(directStorage)
        , m_CommandList(commandList)
        , m_BeginTicks(SDL_GetTicks())
    {
    }

    bool PollPendingOnce()
    {
        bool bAnyDone = false;
        for (size_t i = 0; i < m_Pending.size(); )
        {
            const PendingBatch& pending = m_Pending[i];
            const DirectStorage::BatchState state = m_DirectStorage.PollBatch(pending.m_BatchId);
            if (state == DirectStorage::BatchState::Pending)
            {
                ++i;
                continue;
            }
            if (state != DirectStorage::BatchState::Completed)
            {
                SDL_Log("[TextureCache] DirectStorage texture batch %u failed; falling back to CPU upload",
                    pending.m_BatchId);
                m_Prepared[pending.m_TextureIndex].m_bFailed = true;
            }
            m_DirectStorage.CloseFile(pending.m_File);
            m_Pending[i] = m_Pending.back();
            m_Pending.pop_back();
            bAnyDone = true;
        }
        return bAnyDone;
    }

    bool SubmitTexture(const std::filesystem::path& cachePath, const nvrhi::TextureDesc& desc,
        const std::vector<TextureBandRecord>& bands, std::unique_ptr<MemoryMappedDataReader>& ioData,
        nvrhi::TextureHandle& outTexture)
    {
        if (bands.empty() || bands.size() > m_DirectStorage.GetMaxBatchRequests())
            return false;

        nvrhi::TextureDesc dsDesc = desc;
        dsDesc.initialState = nvrhi::ResourceStates::Common;
        dsDesc.keepInitialState = true;
        nvrhi::TextureHandle texture = m_Rhi.m_NvrhiDevice->createTexture(dsDesc);
        if (!texture)
            return false;
        void* nativeResource = m_Rhi.GetNativeD3D12TextureResource(texture);
        SDL_assert(nativeResource != nullptr);
        if (!nativeResource)
            return false;

        const DirectStorage::FileHandle file = m_DirectStorage.OpenFile(cachePath);
        if (file == DirectStorage::kInvalidFile)
            return false;

        std::vector<DirectStorage::TextureRegionRequest> requests;
        requests.reserve(bands.size());
        for (const TextureBandRecord& band : bands)
        {
            DirectStorage::TextureRegionRequest request;
            request.m_File = file;
            request.m_DestinationResource = nativeResource;
            request.m_FileOffset = band.m_FileOffset;
            request.m_CompressedSize = band.m_CompressedSize;
            request.m_UncompressedSize = band.m_UncompressedSize;
            request.m_Subresource = band.m_Subresource;
            request.m_RegionLeft = band.m_RegionLeft;
            request.m_RegionTop = band.m_RegionTop;
            request.m_RegionFront = band.m_RegionFront;
            request.m_RegionRight = band.m_RegionRight;
            request.m_RegionBottom = band.m_RegionBottom;
            request.m_RegionBack = band.m_RegionBack;
            requests.push_back(request);
        }

        uint32_t batchId = 0;
        for (;;)
        {
            batchId = m_DirectStorage.SubmitTextureBatch(requests);
            if (batchId != 0)
                break;
            if (m_Pending.empty())
            {
                m_DirectStorage.CloseFile(file);
                return false;
            }
            if (!PollPendingOnce())
                SDL_Delay(0);
        }

        PreparedTexture prepared;
        prepared.m_Handle = texture;
        prepared.m_Desc = desc;
        prepared.m_SourceData = std::move(ioData);
        const size_t textureIndex = m_Prepared.size();
        m_Prepared.push_back(std::move(prepared));
        m_Pending.push_back(PendingBatch{ batchId, file, textureIndex });
        m_TextureCount++;
        m_BandCount += static_cast<uint32_t>(bands.size());
        for (const TextureBandRecord& band : bands)
        {
            m_CompressedBytes += band.m_CompressedSize;
            m_UncompressedBytes += band.m_UncompressedSize;
        }
        outTexture = texture;
        return true;
    }

    void Finish()
    {
        if (m_bFinished)
            return;
        m_bFinished = true;

        const uint64_t waitBegin = SDL_GetTicks();
        while (!m_Pending.empty())
        {
            if (!PollPendingOnce())
                SDL_Delay(0);
        }
        const uint64_t waitEnd = SDL_GetTicks();

        if (m_CommandList)
        {
            for (PreparedTexture& prepared : m_Prepared)
            {
                if (prepared.m_bFailed && prepared.m_SourceData)
                {
                    UploadTexture(m_CommandList, prepared.m_Handle, prepared.m_Desc,
                        prepared.m_SourceData->GetData(), prepared.m_SourceData->GetSize());
                }
                m_CommandList->setPermanentTextureState(prepared.m_Handle, nvrhi::ResourceStates::ShaderResource);
            }
        }
        if (m_TextureCount > 0)
        {
            SDL_Log("[TextureCache] DirectStorage committed load: %u textures in %.1f ms (finish wait %.1f ms)",
                m_TextureCount, static_cast<double>(waitEnd - m_BeginTicks),
                static_cast<double>(waitEnd - waitBegin));
        }
        m_Prepared.clear();
    }
};

CommittedTextureLoader::CommittedTextureLoader(GraphicRHI& rhi, DirectStorage& directStorage, nvrhi::ICommandList* cmd)
    : m_Impl(std::make_unique<Impl>(rhi, directStorage, cmd))
{
}

CommittedTextureLoader::~CommittedTextureLoader()
{
    if (m_Impl)
        m_Impl->Finish();
}

bool CommittedTextureLoader::TryLoadTexture(std::string_view fullPath, const nvrhi::TextureDesc& desc,
    std::unique_ptr<MemoryMappedDataReader>& ioData, nvrhi::TextureHandle& outTexture)
{
    if (!m_Impl || !m_Impl->m_DirectStorage.IsAvailable() || fullPath.empty())
        return false;

    const std::filesystem::path sourcePath{ std::string(fullPath) };
    CommittedTextureCacheInfo cacheInfo;
    const void* sourceData = ioData ? ioData->GetData() : nullptr;
    const size_t sourceDataSize = ioData ? ioData->GetSize() : 0;
    if (!EnsureCommittedTextureCache(sourcePath, desc, sourceData, sourceDataSize, m_Impl->m_Rhi, cacheInfo))
    {
        SDL_Log("[TextureCache] Prepare failed for %s", fullPath.data());
        return false;
    }

    if (!m_Impl->SubmitTexture(cacheInfo.m_Path, desc, cacheInfo.m_Bands, ioData, outTexture))
    {
        SDL_Log("[TextureCache] DirectStorage submit failed for %s (%u bands)", fullPath.data(),
            static_cast<uint32_t>(cacheInfo.m_Bands.size()));
        return false;
    }
    return true;
}

void CommittedTextureLoader::Finish()
{
    if (m_Impl)
        m_Impl->Finish();
}

uint32_t CommittedTextureLoader::GetTextureCount() const
{
    return m_Impl ? m_Impl->m_TextureCount : 0;
}

uint32_t CommittedTextureLoader::GetBandCount() const
{
    return m_Impl ? m_Impl->m_BandCount : 0;
}

uint64_t CommittedTextureLoader::GetCompressedBytes() const
{
    return m_Impl ? m_Impl->m_CompressedBytes : 0;
}

uint64_t CommittedTextureLoader::GetUncompressedBytes() const
{
    return m_Impl ? m_Impl->m_UncompressedBytes : 0;
}
