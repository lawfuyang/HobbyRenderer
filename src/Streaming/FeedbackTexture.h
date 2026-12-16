#pragma once

#include <rtxts-ttm/TiledTextureManager.h>

namespace nvfeedback
{
    struct FeedbackTextureTileInfo
    {
        uint32_t m_Mip;
        uint32_t m_XInTexels;
        uint32_t m_YInTexels;
        uint32_t m_WidthInTexels;
        uint32_t m_HeightInTexels;

        bool operator==(const FeedbackTextureTileInfo& b) const
        {
            return m_Mip == b.m_Mip &&
                m_XInTexels == b.m_XInTexels &&
                m_YInTexels == b.m_YInTexels &&
                m_WidthInTexels == b.m_WidthInTexels &&
                m_HeightInTexels == b.m_HeightInTexels;
        }
    };

    // Tiled texture with sampler feedback
    class FeedbackTexture
    {
    public:
        FeedbackTexture(const nvrhi::TextureDesc& desc, rtxts::TiledTextureManager* tiledTextureManager);

        nvrhi::TextureHandle GetReservedTexture()                       { return m_ReservedTexture; }
        nvrhi::SamplerFeedbackTextureHandle GetSamplerFeedbackTexture() { return m_FeedbackTexture; }
        nvrhi::TextureHandle GetMinMipTexture()                         { return m_MinMipTexture; }

        // Dimensions of the sampler feedback map (one entry per feedback texel).
        // Equal to the resolve buffer size in bytes. Used by FeedbackManager to size
        // the CPU-synthesised feedback map when sampler feedback is disabled.
        uint32_t GetFeedbackMapWidth() const  { return m_FeedbackMapWidth; }
        uint32_t GetFeedbackMapHeight() const { return m_FeedbackMapHeight; }
        bool IsTilePacked(uint32_t tileIndex) { return tileIndex >= m_PackedMipDesc.startTileIndexInOverallResource; }
        void GetTileInfo(uint32_t tileIndex, std::vector<FeedbackTextureTileInfo>& tiles);

        // Accessors used by FeedbackManager
        nvrhi::BufferHandle GetFeedbackResolveBuffer(uint32_t frameIndex) { return m_FeedbackResolveBuffers[frameIndex]; }
        uint32_t GetNumTiles() const                     { return m_NumTiles; }
        const nvrhi::TileShape& GetTileShape() const     { return m_TileShape; }
        const nvrhi::PackedMipDesc& GetPackedMipInfo() const { return m_PackedMipDesc; }        const nvrhi::SubresourceTiling& GetSubresourceTiling(uint32_t mip) const
        {
            SDL_assert(mip < m_SubresourceTilings.size());
            return m_SubresourceTilings[mip];
        }
        const std::array<nvrhi::SubresourceTiling, 16>& GetSubresourceTilings() const { return m_SubresourceTilings; }        uint32_t GetTiledTextureId() const               { return m_TiledTextureId; }

        // User-defined index for O(1) lookup into external data structures (e.g., Scene::m_StreamingTextures)
        int  GetUserIndex() const              { return m_UserIndex; }
        void SetUserIndex(int index)           { m_UserIndex = index; }

        // Index within FeedbackManager::m_Textures — set by FeedbackManager::CreateTexture
        uint32_t GetManagerIndex() const       { return m_ManagerIndex; }
        void     SetManagerIndex(uint32_t idx) { m_ManagerIndex = idx; }

    private:
        nvrhi::TextureHandle m_ReservedTexture;
        nvrhi::SamplerFeedbackTextureHandle m_FeedbackTexture;
        std::vector<nvrhi::BufferHandle> m_FeedbackResolveBuffers;
        nvrhi::TextureHandle m_MinMipTexture;

        uint32_t m_NumTiles = 0;
        nvrhi::PackedMipDesc m_PackedMipDesc{};
        nvrhi::TileShape m_TileShape{};
        std::array<nvrhi::SubresourceTiling, 16> m_SubresourceTilings{};

        uint32_t m_FeedbackMapWidth = 0;
        uint32_t m_FeedbackMapHeight = 0;

        uint32_t m_TiledTextureId = 0;
        int m_UserIndex = -1;
        uint32_t m_ManagerIndex = UINT32_MAX;
    };

} // namespace nvfeedback
