// CORTAO prepass: linear depth plus a low-precision sphere-mapped normal in an R32_UINT, with all
// packed mips generated from the same dispatch (the reference's recursive downsample).
//
// The engine's reverse-depth infinite projection gives depth = nearZ / viewZ, so linearDepth =
// viewZ with depthScale = 1 / nearZ and depthOffset = 0. depth 0 is sky, which the prepass skips.

#define CORTAO_HLSL 1
#define CORTAO_PERSPECTIVE_PROJECTION 1
#define CORTAO_16_BIT 0
#define CORTAO_PACKED_NORMAL_BITS 10

#include "Common.hlsli"
#include "srrhi/hlsl/Cortao.hlsli"
// Downloaded from https://github.com/theagentd/CORTAO into external/ (see CMakeLists.txt).
#include "CORTAOPrepass.h"

static const srrhi::CortaoPrepassParams g_Params = srrhi::CortaoPrepassInputs::GetConst();

static const Texture2D<float>  g_Depth   = srrhi::CortaoPrepassInputs::GetDepth();
static const Texture2D<float2> g_Normals = srrhi::CortaoPrepassInputs::GetNormals();

static RWTexture2D<uint> g_PackedMip0 = srrhi::CortaoPrepassInputs::GetPackedMip0();
static RWTexture2D<uint> g_PackedMip1 = srrhi::CortaoPrepassInputs::GetPackedMip1();
static RWTexture2D<uint> g_PackedMip2 = srrhi::CortaoPrepassInputs::GetPackedMip2();
static RWTexture2D<uint> g_PackedMip3 = srrhi::CortaoPrepassInputs::GetPackedMip3();
static RWTexture2D<uint> g_PackedMip4 = srrhi::CortaoPrepassInputs::GetPackedMip4();
static RWTexture2D<uint> g_PackedMip5 = srrhi::CortaoPrepassInputs::GetPackedMip5();
static RWTexture2D<uint> g_PackedMip6 = srrhi::CortaoPrepassInputs::GetPackedMip6();
static RWTexture2D<uint> g_PackedMip7 = srrhi::CortaoPrepassInputs::GetPackedMip7();

// The reference binds an array of eight RWTexture2D objects and indexes it with the unrolled mip
// loop; srrhi declares one binding per mip, so the same constant index picks the binding here.
void CortaoWritePackedMip(cortao_int mipLevel, cortao_int2 pixelCoords, cortao_uint data)
{
    if (mipLevel == 0)      g_PackedMip0[pixelCoords] = data;
    else if (mipLevel == 1) g_PackedMip1[pixelCoords] = data;
    else if (mipLevel == 2) g_PackedMip2[pixelCoords] = data;
    else if (mipLevel == 3) g_PackedMip3[pixelCoords] = data;
    else if (mipLevel == 4) g_PackedMip4[pixelCoords] = data;
    else if (mipLevel == 5) g_PackedMip5[pixelCoords] = data;
    else if (mipLevel == 6) g_PackedMip6[pixelCoords] = data;
    else                    g_PackedMip7[pixelCoords] = data;
}

cortao_float cortao_loadDepth(cortao_int2 pixelCoords)
{
    return g_Depth.Load(int3(pixelCoords, 0));
}

cortao_float3 cortao_loadNormal(cortao_int2 pixelCoords)
{
    float3 worldNormal = DecodeOctNormal(g_Normals.Load(int3(pixelCoords, 0)));
    return cortao_float3(WorldToViewNormal(worldNormal, g_Params.worldToView));
}

void cortao_writePackedData(cortao_int2 pixelCoords, cortao_int mipLevel, cortao_uint data)
{
    CortaoWritePackedMip(mipLevel, pixelCoords, data);
}

[numthreads(8, 8, 1)]
void CortaoPrepass_CSMain(uint2 pixelCoords : SV_DispatchThreadID)
{
    // The downloaded header declares its own parameter struct; this project's layout lives in
    // Cortao.sr (srrhi), so the same field names also drive the C++ constant-buffer setters.
    CORTAOPrepassParameters params;
    params.packedResolution = g_Params.packedResolution;
    params.depthScale       = g_Params.depthScale;
    params.depthOffset      = g_Params.depthOffset;
    params.randomSeed       = g_Params.randomSeed;
    params.mipCount         = g_Params.mipCount;

    cortao_prepass(pixelCoords, params);
}
