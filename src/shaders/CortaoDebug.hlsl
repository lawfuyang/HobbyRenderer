// Debug Mode 14 resolve for CORTAO: copies the selected AO buffer into the shared RTAO debug view.

#include "Common.hlsli"
#include "srrhi/hlsl/Cortao.hlsli"

static const Texture2D<float>    g_AO          = srrhi::CortaoDebugInputs::GetAO();
static RWTexture2D<float4>       g_DebugOutput = srrhi::CortaoDebugInputs::GetDebugOutput();

[numthreads(8, 8, 1)]
void CortaoDebug_CSMain(uint2 threadId : SV_DispatchThreadID)
{
    uint width = 0;
    uint height = 0;
    g_AO.GetDimensions(width, height);
    if (any(threadId >= uint2(width, height)))
        return;

    float occlusion = g_AO.Load(int3(threadId, 0));
    g_DebugOutput[threadId] = float4(occlusion, occlusion, occlusion, 1.0f);
}
