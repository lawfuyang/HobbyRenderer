// CORTAO main pass: circular occluder construction, occluder-LUT ray tracing and occlusion resolve.
// CORTAO_SAMPLE_COUNT is a shader permutation define (4, 8, 16 or 32); the loop must stay unrolled.

#define CORTAO_HLSL 1
#define CORTAO_PERSPECTIVE_PROJECTION 1
#define CORTAO_16_BIT 0
#define CORTAO_PACKED_NORMAL_BITS 10
#define CORTAO_RAY_COUNT 16
#define CORTAO_OCCLUDER_LOOKUP_TABLE 1

#ifndef CORTAO_SAMPLE_COUNT
    #error "CORTAO_SAMPLE_COUNT must be defined to 4, 8, 16 or 32."
#endif

#include "Common.hlsli"
#include "srrhi/hlsl/Cortao.hlsli"
// Downloaded from https://github.com/theagentd/CORTAO into external/ (see CMakeLists.txt).
#include "CORTAOMainPass.h"

static const srrhi::CortaoMainPassParams g_Params = srrhi::CortaoMainPassInputs::GetConst();

static const Texture2D<uint>   g_PackedData     = srrhi::CortaoMainPassInputs::GetPackedData();
static const Texture2D<float2> g_Normals        = srrhi::CortaoMainPassInputs::GetNormals();
static const Texture3D<uint>   g_OccluderLookup = srrhi::CortaoMainPassInputs::GetOccluderLookup();
static const SamplerState      g_BorderSampler  = srrhi::CortaoMainPassInputs::GetBorderSampler();
static const SamplerState      g_ClampSampler   = srrhi::CortaoMainPassInputs::GetClampSampler();
static RWTexture2D<float>      g_Output         = srrhi::CortaoMainPassInputs::GetOutput();

cortao_uint cortao_samplePackedData(cortao_float2 texCoords, cortao_float mipmap)
{
    return g_PackedData.SampleLevel(g_BorderSampler, texCoords, mipmap); // SM6.7 integer sampling
}

cortao_half3 cortao_loadNormal(cortao_int2 pixelCoords)
{
    float3 worldNormal = DecodeOctNormal(g_Normals.Load(int3(pixelCoords, 0)));
    return cortao_half3(WorldToViewNormal(worldNormal, g_Params.worldToView));
}

cortao_uint cortao_sampleOccluderLookupTable(cortao_float3 texCoords)
{
    return g_OccluderLookup.SampleLevel(g_ClampSampler, texCoords, 0.0); // SM6.7 integer sampling
}

void cortao_writeResult(cortao_int2 pixelCoords, cortao_half occlusion, cortao_half3 bentNormal,
                        cortao_half3x3 tangentSpaceTransform, cortao_uint rayBits)
{
    g_Output[pixelCoords] = occlusion;
}

// Reorders the threads inside the workgroup to be more cache coherent when sampling the packed data.
uint2 CortaoDeinterleave(uint index)
{
    uint2 p = uint2(index, index) >> uint2(0, 1);
    p &= 0x5555u;
    p = (p ^ (p >> 1u)) & 0x3333u;
    p = (p ^ (p >> 2u)) & 0x0f0fu;
    p = (p ^ (p >> 4u)) & 0x00ffu;
    return p;
}

#define CORTAO_WORKGROUP_SIZE 16 // 16x16: cache coherency vs. scheduler flexibility

[numthreads(CORTAO_WORKGROUP_SIZE, CORTAO_WORKGROUP_SIZE, 1)]
void CortaoMain_CSMain(uint2 workgroupID : SV_GroupID, uint localIndex : SV_GroupIndex)
{
    uint2 pixelCoords = workgroupID * uint2(CORTAO_WORKGROUP_SIZE, CORTAO_WORKGROUP_SIZE)
                      + CortaoDeinterleave(localIndex);

    // The downloaded header declares its own parameter struct; this project's layout lives in
    // Cortao.sr (srrhi), so the same field names also drive the C++ constant-buffer setters.
    CORTAOMainPassParameters params;
    params.packedResolution = g_Params.packedResolution;
    params.randomSeed       = g_Params.randomSeed;
    params.normalBias       = g_Params.normalBias;
    params.radius           = g_Params.radius;
    params.unprojectParams  = g_Params.unprojectParams;
    params.projectionParams = g_Params.projectionParams;
    params.maxApparentCircleRadiusCoefficient = g_Params.maxApparentCircleRadiusCoefficient;
    params.mipBias          = g_Params.mipBias;
    params.inverseMaxSlopeCompensation = g_Params.inverseMaxSlopeCompensation;
    params.backfaceThreshold = g_Params.backfaceThreshold;
    params.backfaceBoost     = g_Params.backfaceBoost;

    cortao_mainPass(pixelCoords, params);
}
