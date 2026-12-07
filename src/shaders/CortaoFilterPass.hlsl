// CORTAO filter pass: sparse bilateral prefilter of the main pass' occlusion, one thread per 2x2
// pixel block so four pixels come from each Gather. It conditions the output for TAA; it does not
// aim to remove the noise by itself.

#define CORTAO_HLSL 1
#define CORTAO_PERSPECTIVE_PROJECTION 1
#define CORTAO_16_BIT 1 // recommended for this pass, requires -enable-16bit-types
#define CORTAO_PACKED_NORMAL_BITS 10
#define CORTAO_LARGE_FILTER 0      // 5-tap
#define CORTAO_FILTER_SYMMETRY 1   // centered kernel, better contact shadows

#include "Common.hlsli"
#include "srrhi/hlsl/Cortao.hlsli"
// Downloaded from https://github.com/theagentd/CORTAO into external/ (see CMakeLists.txt).
#include "CORTAOFilterPass.h"

static const srrhi::CortaoFilterPassParams g_Params = srrhi::CortaoFilterPassInputs::GetConst();

static const Texture2D<uint>  g_PackedData    = srrhi::CortaoFilterPassInputs::GetPackedData();
static const Texture2D<float> g_SSAO          = srrhi::CortaoFilterPassInputs::GetSSAO();
static const SamplerState     g_BorderSampler = srrhi::CortaoFilterPassInputs::GetBorderSampler();
static RWTexture2D<float>     g_FilterOutput  = srrhi::CortaoFilterPassInputs::GetFilterOutput();

cortao_uint4 cortao_gatherPackedData(cortao_float2 texCoords, cortao_int2 offset)
{
    return g_PackedData.Gather(g_BorderSampler, texCoords, offset); // SM6.7 integer gather
}

cortao_half4 cortao_gatherSSAO(cortao_float2 texCoords, cortao_int2 offset)
{
    return g_SSAO.Gather(g_BorderSampler, texCoords, offset);
}

void cortao_writeFilterOutput(cortao_int2 pixelCoords, cortao_half ssao)
{
    g_FilterOutput[pixelCoords] = ssao;
}

[numthreads(8, 8, 1)] // each thread processes a 2x2 block, so effectively 16x16
void CortaoFilter_CSMain(uint2 threadId : SV_DispatchThreadID)
{
    // The downloaded header declares its own parameter struct; this project's layout lives in
    // Cortao.sr (srrhi), so the same field names also drive the C++ constant-buffer setters.
    CORTAOFilterPassParameters params;
    params.packedResolution  = g_Params.packedResolution;
    params.depthSensitivity  = g_Params.depthSensitivity;
    params.normalSensitivity = g_Params.normalSensitivity;

    cortao_filterPass(threadId, params);
}
