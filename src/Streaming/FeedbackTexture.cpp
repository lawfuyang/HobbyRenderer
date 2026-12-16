#include "FeedbackTexture.h"
#include "../Renderer.h"

namespace nvfeedback
{
    FeedbackTexture::FeedbackTexture(const nvrhi::TextureDesc& desc, rtxts::TiledTextureManager* tiledTextureManager)
    {
        nvrhi::IDevice* device = g_Renderer.m_RHI->m_NvrhiDevice;

        // Create reserved (tiled/sparse) texture
        {
            nvrhi::TextureDesc textureDesc = desc;
            textureDesc.isTiled = true;
            // DirectStorage tile/texture-region destinations must be in COMMON; the bindless bindings and nvrhi's
            // writeTexture path both accept the reserved texture staying in that state.
            textureDesc.initialState = nvrhi::ResourceStates::Common;
            textureDesc.keepInitialState = true;
            textureDesc.debugName = "Reserved Texture";
            m_ReservedTexture = device->createTexture(textureDesc);
        }

        SDL_assert(m_ReservedTexture && "Failed to create reserved texture");

        // Query tiling info
        m_NumTiles = 0;
        m_PackedMipDesc = {};
        m_TileShape = {};
        uint32_t mipLevels = desc.mipLevels;
        std::array<nvrhi::SubresourceTiling, 16> tilingsInfo{};
        device->getTextureTiling(m_ReservedTexture, &m_NumTiles, &m_PackedMipDesc, &m_TileShape, &mipLevels, tilingsInfo.data());

        SDL_assert(m_NumTiles > 0 && "getTextureTiling() returned zero tiles");
        m_SubresourceTilings = tilingsInfo;

        // Register with TTM
        rtxts::TiledLevelDesc tiledLevelDescs[16]{};
        rtxts::TiledTextureDesc tiledTextureDesc{};
        tiledTextureDesc.textureWidth = desc.width;
        tiledTextureDesc.textureHeight = desc.height;
        tiledTextureDesc.tiledLevelDescs = tiledLevelDescs;
        tiledTextureDesc.regularMipLevelsNum = m_PackedMipDesc.numStandardMips;
        tiledTextureDesc.packedMipLevelsNum = m_PackedMipDesc.numPackedMips;
        tiledTextureDesc.packedTilesNum = m_PackedMipDesc.numTilesForPackedMips;
        tiledTextureDesc.tileWidth = m_TileShape.widthInTexels;
        tiledTextureDesc.tileHeight = m_TileShape.heightInTexels;

        for (uint32_t i = 0; i < tiledTextureDesc.regularMipLevelsNum; ++i)
        {
            tiledLevelDescs[i].widthInTiles = tilingsInfo[i].widthInTiles;
            tiledLevelDescs[i].heightInTiles = tilingsInfo[i].heightInTiles;
        }

        tiledTextureManager->AddTiledTexture(tiledTextureDesc, m_TiledTextureId);

        // Feedback map geometry — one MinMip entry per feedback texel. Needed to size the
        // resolve buffers, and (when sampler feedback is disabled) to size the
        // CPU-synthesised feedback map that FeedbackManager feeds to TTM instead.
        const rtxts::TextureDesc feedbackDesc = tiledTextureManager->GetTextureDesc(m_TiledTextureId, rtxts::eFeedbackTexture);
        m_FeedbackMapWidth  = (desc.width  - 1) / feedbackDesc.textureOrMipRegionWidth  + 1;
        m_FeedbackMapHeight = (desc.height - 1) / feedbackDesc.textureOrMipRegionHeight + 1;

        // Create sampler feedback texture (D3D12 only).
        // Skipped when sampler feedback is unavailable (unsupported device such as
        // RenderDoc, or --disable-sampler-feedback): FeedbackManager then synthesises
        // the feedback map on the CPU instead of resolving it from the GPU, so neither
        // the feedback texture nor its readback buffers are needed.
        if (g_Renderer.IsSamplerFeedbackEnabled())
        {
            nvrhi::SamplerFeedbackTextureDesc samplerFeedbackTextureDesc{};
            samplerFeedbackTextureDesc.samplerFeedbackFormat = nvrhi::SamplerFeedbackFormat::MinMipOpaque;
            samplerFeedbackTextureDesc.samplerFeedbackMipRegionX = feedbackDesc.textureOrMipRegionWidth;
            samplerFeedbackTextureDesc.samplerFeedbackMipRegionY = feedbackDesc.textureOrMipRegionHeight;
            samplerFeedbackTextureDesc.samplerFeedbackMipRegionZ = m_TileShape.depthInTexels;
            samplerFeedbackTextureDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
            samplerFeedbackTextureDesc.keepInitialState = true;
            m_FeedbackTexture = device->createSamplerFeedbackTexture(m_ReservedTexture, samplerFeedbackTextureDesc);

            // Create readback (resolve) buffers — one per frame-in-flight
            m_FeedbackResolveBuffers.resize(3);
            for (uint32_t i = 0; i < 3; i++)
            {
                nvrhi::BufferDesc bufferDesc{};
                bufferDesc.byteSize = (uint64_t)m_FeedbackMapWidth * m_FeedbackMapHeight;
                bufferDesc.cpuAccess = nvrhi::CpuAccessMode::Read;
                bufferDesc.initialState = nvrhi::ResourceStates::ResolveDest;
                bufferDesc.debugName = "Feedback Resolve Buffer";
                m_FeedbackResolveBuffers[i] = device->createBuffer(bufferDesc);
            }
        }

        // Create MinMip texture (R8_UINT, one byte per feedback tile).
        // DXGI_FORMAT_R8_UINT is the canonical format per the D3D12 sampler-feedback
        // spec: decodeSamplerFeedback outputs R8_UINT for MinMipOpaque.
        // Each texel stores the minimum resident mip index (0–15) for that tile region.
        // Use Load() in shaders to read exact tile values — no sampler/reduction needed.
        {
            rtxts::TextureDesc minMipDesc = tiledTextureManager->GetTextureDesc(m_TiledTextureId, rtxts::eMinMipTexture);

            nvrhi::TextureDesc textureDesc{};
            textureDesc.width = minMipDesc.textureOrMipRegionWidth;
            textureDesc.height = minMipDesc.textureOrMipRegionHeight;
            textureDesc.format = nvrhi::Format::R8_UINT;
            textureDesc.initialState = nvrhi::ResourceStates::ShaderResource;
            textureDesc.keepInitialState = true;
            textureDesc.debugName = "MinMip Texture";
            m_MinMipTexture = device->createTexture(textureDesc);
        }
    }

    void FeedbackTexture::GetTileInfo(uint32_t tileIndex, std::vector<FeedbackTextureTileInfo>& tiles)
    {
        tiles.clear();

        const nvrhi::TextureDesc textureDesc = m_ReservedTexture->getDesc();
        bool bIsBlockCompressed = (textureDesc.format >= nvrhi::Format::BC1_UNORM &&
                                  textureDesc.format <= nvrhi::Format::BC7_UNORM_SRGB);

        if (IsTilePacked(tileIndex))
        {
            // Packed mips: return one entry per packed mip level
            for (uint32_t mip = m_PackedMipDesc.numStandardMips;
                 mip < uint32_t(m_PackedMipDesc.numStandardMips + m_PackedMipDesc.numPackedMips);
                 mip++)
            {
                uint32_t width  = std::max(textureDesc.width  >> mip, 1u);
                uint32_t height = std::max(textureDesc.height >> mip, 1u);

                if (bIsBlockCompressed)
                {
                    width  = ((width  + 3) / 4) * 4;
                    height = ((height + 3) / 4) * 4;
                }

                FeedbackTextureTileInfo tile;
                tile.m_XInTexels = 0;
                tile.m_YInTexels = 0;
                tile.m_Mip = mip;
                tile.m_WidthInTexels = width;
                tile.m_HeightInTexels = height;
                tiles.push_back(tile);
            }
        }
        else
        {
            // Standard tile
            const std::vector<rtxts::TileCoord>& tileCoords = g_Renderer.m_FeedbackManager->GetTiledTextureManager()->GetTileCoordinates(m_TiledTextureId);
            uint32_t tileX = tileCoords[tileIndex].x;
            uint32_t tileY = tileCoords[tileIndex].y;
            uint32_t mip   = tileCoords[tileIndex].mipLevel;

            uint32_t width  = m_TileShape.widthInTexels;
            uint32_t height = m_TileShape.heightInTexels;

            uint32_t subresourceWidth  = std::max(textureDesc.width  >> mip, 1u);
            uint32_t subresourceHeight = std::max(textureDesc.height >> mip, 1u);

            if (bIsBlockCompressed)
            {
                subresourceWidth  = ((subresourceWidth  + 3) / 4) * 4;
                subresourceHeight = ((subresourceHeight + 3) / 4) * 4;
            }

            uint32_t x = tileX * width;
            uint32_t y = tileY * height;

            // Clamp to subresource boundary
            if (x + width  > subresourceWidth)  width  = subresourceWidth  - x;
            if (y + height > subresourceHeight) height = subresourceHeight - y;

            FeedbackTextureTileInfo tile;
            tile.m_XInTexels = x;
            tile.m_YInTexels = y;
            tile.m_Mip = mip;
            tile.m_WidthInTexels = width;
            tile.m_HeightInTexels = height;
            tiles.push_back(tile);
        }
    }

} // namespace nvfeedback
