#include "Common.hlsli"
#include "srrhi/hlsl/OitResolve.hlsli"

static const StructuredBuffer<uint>           g_Head  = srrhi::OitResolveInputs::GetHead();
static const StructuredBuffer<srrhi::OitNode> g_Nodes = srrhi::OitResolveInputs::GetNodes();

#define OIT_NODE_INVALID          0xFFFFFFFFu
#define OIT_RESOLVE_MAX_FRAGMENTS 64

// Walks the per-pixel transparent list, sorts the fragments nearest-first by camera distance, and composites them
// front-to-back into a premultiplied colour C and a transmittance T. The pass blends (One, SrcAlpha) over HDR, so
// the final pixel is C + T * background - which is the exact over-operator for the (sorted) transparent stack.
float4 PSMain(FullScreenVertexOut input) : SV_Target
{
    const srrhi::OitResolveConstants c = srrhi::OitResolveInputs::GetConstants();
    const uint2 px = uint2(input.pos.xy);
    const uint pixelIndex = px.y * c.m_Width + px.x;

    srrhi::OitNode frags[OIT_RESOLVE_MAX_FRAGMENTS];
    uint count = 0;
    uint nodeIdx = g_Head[pixelIndex];
    // Walk the whole list (up to the array capacity). The push order is whatever the atomic exchange
    // produced, so the set of fragments kept here must not depend on it - capping the walk at m_Layers
    // would keep an arbitrary subset and drop the nearest ones, which both tints the opaque background
    // through more than it should and wobbles frame to frame as that order changes.
    [loop]
    while (nodeIdx != OIT_NODE_INVALID && count < OIT_RESOLVE_MAX_FRAGMENTS)
    {
        const srrhi::OitNode n = g_Nodes[nodeIdx];
        frags[count++] = n;
        nodeIdx = n.next;
    }

    // Insertion sort, nearest first.
    for (uint i = 1; i < count; ++i)
    {
        srrhi::OitNode key = frags[i];
        uint j = i;
        while (j > 0 && frags[j - 1].depth > key.depth)
        {
            frags[j] = frags[j - 1];
            --j;
        }
        frags[j] = key;
    }

    // Composite only the nearest m_Layers (the sorted order makes that a deterministic prefix of the list).
    const uint layers = min(count, c.m_Layers);

    // Front-to-back over operator, accumulated premultiplied.
    float3 C = 0.0f;
    float  T = 1.0f;
    for (uint k = 0; k < layers; ++k)
    {
        const float a = frags[k].color.a;
        C += T * frags[k].color.rgb * a;
        T *= (1.0f - a);
    }
    return float4(C, T);
}
