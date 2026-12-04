#include "Common.hlsli"
#include "srrhi/hlsl/ComputeRasterReplay.hlsli"

/*
        The compute software raster's replay (docs/visibility_buffer_implementation_plan.md, phase 7).

        ClusterComputeRaster.hlsl decided which samples its triangles cover and kept the nearest one per pixel.
        This pass is one fragment per pixel: it hands that sample's depth and id back to the hardware, so the
        depth test, the depth write and the stencil replace stay the rasteriser's own. That is what makes the
        software path authoritative for depth without writing the depth buffer from compute (D24S8 is not a
        UAV, and it carries the base pass' stencil coverage mask).

        A pixel with no key, or with a key whose depth the base pass already beat, is discarded, which leaves
        its depth, stencil and visibility id exactly as the mesh path wrote them.
*/

static const srrhi::ComputeRasterReplayConstants g_Replay = srrhi::ComputeRasterReplayInputs::GetConstants();
static const StructuredBuffer<uint64_t> g_Coverage = srrhi::ComputeRasterReplayInputs::GetCoverage();

struct ReplayPixelOut
{
    uint  m_Id    : SV_Target;
    float m_Depth : SV_Depth;
};

ReplayPixelOut PSMain(FullScreenVertexOut input)
{
    const uint2 pixel = uint2(input.pos.xy);
    const uint64_t key = g_Coverage[pixel.y * g_Replay.m_Width + pixel.x];

    // Nothing was compute-rasterised into this pixel.
    if (key == 0)
        discard;

    ReplayPixelOut output;
    output.m_Depth = asfloat(uint(key >> 32));
    output.m_Id = uint(key);
    return output;
}
