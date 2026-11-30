#include "Common.hlsli"
#include "srrhi/hlsl/OitComposite.hlsli"

static const Texture2D<float4> g_Accum  = srrhi::OitCompositeInputs::GetAccum();
static const Texture2D<float4> g_Reveal = srrhi::OitCompositeInputs::GetReveal();

SamplerState g_PointClampSampler : register(s0);

// Resolves Weighted, Blended OIT into the lit HDR. The colour is the weighted average accum.rgb / accum.a; the
// output alpha is the revealage (product of (1 - alpha)). The pass blends (InvSrcAlpha, SrcAlpha) over HDR, which
// gives colour * (1 - reveal) + dst * reveal, i.e. the transparent layers over the background they transmit.
float4 PSMain(FullScreenVertexOut input) : SV_Target
{
    const float4 accum  = g_Accum.SampleLevel(g_PointClampSampler, input.uv, 0);
    const float4 revealSample = g_Reveal.SampleLevel(g_PointClampSampler, input.uv, 0);
    const float reveal = revealSample.r;
    const float3 color = accum.rgb / max(accum.a, 1e-5);
    return float4(color, reveal);
}
