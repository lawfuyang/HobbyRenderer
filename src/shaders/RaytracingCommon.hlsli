#ifndef RAYTRACING_COMMON_HLSLI
#define RAYTRACING_COMMON_HLSLI

#include "Bindless.hlsli"
#include "MeshCommon.hlsli"
#include "RNG.hlsli"

#include "srrhi/hlsl/Common.hlsli"
#include "srrhi/hlsl/Instance.hlsli"

struct RayHitInfo
{
    uint m_InstanceIndex;
    uint m_PrimitiveIndex;
    float2 m_Barycentrics;
    float m_RayT;
};

struct FullHitAttributes
{
    float3 m_WorldPos;
    float3 m_WorldNormal;
    float3 m_WorldTangent;
    float m_TangentSign;
    float2 m_Uv;
};

struct TriangleVertices
{
    srrhi::Vertex v0, v1, v2;
};

TriangleVertices GetTriangleVertices(
    uint primitiveIndex,
    uint lodIndex,
    srrhi::MeshData mesh,
    StructuredBuffer<uint> indices,
    StructuredBuffer<srrhi::VertexQuantized> vertices)
{
    uint baseIndex = mesh.m_IndexOffsets[lodIndex];
    uint i0 = indices[baseIndex + 3 * primitiveIndex + 0];
    uint i1 = indices[baseIndex + 3 * primitiveIndex + 1];
    uint i2 = indices[baseIndex + 3 * primitiveIndex + 2];

    TriangleVertices tv;
    tv.v0 = UnpackVertex(vertices[i0]);
    tv.v1 = UnpackVertex(vertices[i1]);
    tv.v2 = UnpackVertex(vertices[i2]);
    return tv;
}

FullHitAttributes GetFullHitAttributes(
    RayHitInfo hit,
    RayDesc ray,
    srrhi::PerInstanceData inst,
    srrhi::MeshData mesh,
    StructuredBuffer<uint> indices,
    StructuredBuffer<srrhi::VertexQuantized> vertices)
{
    TriangleVertices tv = GetTriangleVertices(hit.m_PrimitiveIndex, inst.m_LODIndex, mesh, indices, vertices);

    float3 bary = float3(1.0f - hit.m_Barycentrics.x - hit.m_Barycentrics.y, hit.m_Barycentrics.x, hit.m_Barycentrics.y);

    FullHitAttributes attr;
    attr.m_WorldPos = ray.Origin + ray.Direction * hit.m_RayT;
    
    float3 localNormal = tv.v0.m_Normal * bary.x + tv.v1.m_Normal * bary.y + tv.v2.m_Normal * bary.z;
    attr.m_WorldNormal = TransformNormal(localNormal, inst.m_World);
    
    float3 localTangent = tv.v0.m_Tangent.xyz * bary.x + tv.v1.m_Tangent.xyz * bary.y + tv.v2.m_Tangent.xyz * bary.z;
    attr.m_WorldTangent = TransformNormal(localTangent, inst.m_World);
    attr.m_TangentSign = tv.v0.m_Tangent.w * bary.x + tv.v1.m_Tangent.w * bary.y + tv.v2.m_Tangent.w * bary.z;
    
    attr.m_Uv = tv.v0.m_Uv * bary.x + tv.v1.m_Uv * bary.y + tv.v2.m_Uv * bary.z;

    return attr;
}

float2 GetInterpolatedUV(
    uint primitiveIndex,
    uint lodIndex,
    float2 barycentrics,
    srrhi::MeshData mesh,
    StructuredBuffer<uint> indices,
    StructuredBuffer<srrhi::VertexQuantized> vertices)
{
    TriangleVertices tv = GetTriangleVertices(primitiveIndex, lodIndex, mesh, indices, vertices);
    return tv.v0.m_Uv * (1.0f - barycentrics.x - barycentrics.y) + tv.v1.m_Uv * barycentrics.x + tv.v2.m_Uv * barycentrics.y;
}

// Position and interpolated normal of a hit, and nothing else.
//
// Cheaper than GetFullHitAttributes: it skips the tangent transform and the UV interpolation, which
// are only needed for material shading. Cache queries and any other hit consumer that only needs the
// geometric frame should use this.
struct PositionNormal
{
    float3 m_WorldPos;
    float3 m_WorldNormal;
};

PositionNormal GetPositionNormal(
    RayHitInfo hit,
    RayDesc ray,
    srrhi::PerInstanceData inst,
    srrhi::MeshData mesh,
    StructuredBuffer<uint> indices,
    StructuredBuffer<srrhi::VertexQuantized> vertices)
{
    TriangleVertices tv = GetTriangleVertices(hit.m_PrimitiveIndex, inst.m_LODIndex, mesh, indices, vertices);

    float3 bary = float3(1.0f - hit.m_Barycentrics.x - hit.m_Barycentrics.y, hit.m_Barycentrics.x, hit.m_Barycentrics.y);
    float3 localNormal = tv.v0.m_Normal * bary.x + tv.v1.m_Normal * bary.y + tv.v2.m_Normal * bary.z;

    PositionNormal result;
    result.m_WorldPos    = ray.Origin + ray.Direction * hit.m_RayT;
    result.m_WorldNormal = TransformNormal(localNormal, inst.m_World);
    return result;
}

bool AlphaTest(
    float2 uv,
    srrhi::MaterialConstants mat,
    float lod = 0.0f)
{
    if (mat.m_AlphaMode == srrhi::CommonConsts::ALPHA_MODE_OPAQUE)
        return true;
    
    if (mat.m_AlphaMode == srrhi::CommonConsts::ALPHA_MODE_MASK)
    {
        float alpha = mat.m_BaseColor.w;
        if ((mat.m_TextureFlags & srrhi::CommonConsts::TEXFLAG_ALBEDO) != 0)
        {
            alpha *= SampleBindlessStreamedTextureLevel(mat.m_AlbedoTextureIndex, mat.m_AlbedoSamplerIndex,
                                                        mat.m_AlbedoMinMipIndex, uv, lod,
                                                        uint2(mat.m_MinMipDimsX, mat.m_MinMipDimsY)).w;
        }
        return alpha >= mat.m_AlphaCutoff;
    }

    return true;
}

// --- Shared inline ray tracing -----------------------------------------------
// Standard ray trace with alpha mask/blend support. Used by PathTracer.
// Scene resources are passed as parameters
// because each shader binds them from different srrhi input namespaces.
bool TraceRayStandard(
    RayDesc ray,
    inout RNG rng,
    out RayHitInfo hit,
    RaytracingAccelerationStructure sceneAS,
    StructuredBuffer<srrhi::PerInstanceData> instances,
    StructuredBuffer<srrhi::MeshData> meshData,
    StructuredBuffer<srrhi::MaterialConstants> materials,
    StructuredBuffer<uint> indices,
    StructuredBuffer<srrhi::VertexQuantized> vertices)
{
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES, RAYQUERY_FLAG_ALLOW_OPACITY_MICROMAPS> q;
    q.TraceRayInline(sceneAS, RAY_FLAG_NONE, 0xFF, ray);

    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            uint instanceIndex  = q.CandidateInstanceIndex();
            uint primitiveIndex = q.CandidatePrimitiveIndex();
            float2 bary         = q.CandidateTriangleBarycentrics();

            srrhi::PerInstanceData inst = instances[instanceIndex];
            srrhi::MeshData mesh        = meshData[inst.m_MeshDataIndex];
            srrhi::MaterialConstants mat= materials[inst.m_MaterialIndex];

            float2 uvSample = GetInterpolatedUV(primitiveIndex, 0, bary, mesh, indices, vertices);

            if (mat.m_AlphaMode == srrhi::CommonConsts::ALPHA_MODE_MASK)
            {
                if (AlphaTest(uvSample, mat))
                    q.CommitNonOpaqueTriangleHit();
            }
            else if (mat.m_AlphaMode == srrhi::CommonConsts::ALPHA_MODE_BLEND)
            {
                float alpha = mat.m_BaseColor.w;
                if ((mat.m_TextureFlags & srrhi::CommonConsts::TEXFLAG_ALBEDO) != 0)
                {
                    alpha *= SampleBindlessStreamedTextureLevel(mat.m_AlbedoTextureIndex, mat.m_AlbedoSamplerIndex,
                                                                mat.m_AlbedoMinMipIndex, uvSample, 0.0f,
                                                                uint2(mat.m_MinMipDimsX, mat.m_MinMipDimsY)).w;
                }

                // For transmissive materials, always keep the hit and let the BSDF branch
                // decide reflection/transmission. Otherwise use stochastic alpha coverage.
                if (mat.m_TransmissionFactor > 0.0f || NextFloat(rng) < saturate(alpha))
                    q.CommitNonOpaqueTriangleHit();
            }
        }
    }

    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        hit.m_InstanceIndex  = q.CommittedInstanceIndex();
        hit.m_PrimitiveIndex = q.CommittedPrimitiveIndex();
        hit.m_Barycentrics   = q.CommittedTriangleBarycentrics();
        hit.m_RayT           = q.CommittedRayT();
        return true;
    }

    hit = (RayHitInfo)0;
    return false;
}

struct PBRAttributes
{
    float3 baseColor;
    float alpha;
    float roughness;
    float metallic;
    float3 emissive;
    float3 normal;
};

// Emitted radiance of a material at a surface point, with no throughput applied. Shared by the hit
// shading and by the emissive-triangle light sampler, so a surface found by a ray and the same surface
// sampled as a light agree on what it emits.
//
// Every map is read through the residency-aware helper: a tiled texture's finest mip may not be mapped yet
// (nothing records sampler feedback in the reference path tracer), and a plain sample would read zero - which
// is why an emissive lamp's shade came out black while the raster path, whose base pass records feedback, drew
// it lit.
float3 EvalEmissive(srrhi::MaterialConstants mat, float2 uv, float lod = 0.0f)
{
    float3 emissive = mat.m_EmissiveFactor.xyz;
    if ((mat.m_TextureFlags & srrhi::CommonConsts::TEXFLAG_EMISSIVE) != 0)
    {
        emissive *= SampleBindlessStreamedTextureLevel(mat.m_EmissiveTextureIndex, mat.m_EmissiveSamplerIndex,
                                                      mat.m_EmissiveMinMipIndex, uv, lod,
                                                      uint2(mat.m_MinMipDimsX, mat.m_MinMipDimsY)).xyz;
    }
    return emissive;
}

PBRAttributes GetPBRAttributes(FullHitAttributes attr, srrhi::MaterialConstants mat, float lod = 0.0f)
{
    PBRAttributes pbrAttr;
    pbrAttr.baseColor = mat.m_BaseColor.xyz;
    pbrAttr.alpha = mat.m_BaseColor.w;
    if ((mat.m_TextureFlags & srrhi::CommonConsts::TEXFLAG_ALBEDO) != 0)
    {
        float4 albedoSample = SampleBindlessStreamedTextureLevel(mat.m_AlbedoTextureIndex, mat.m_AlbedoSamplerIndex,
                                                                 mat.m_AlbedoMinMipIndex, attr.m_Uv, lod,
                                                                 uint2(mat.m_MinMipDimsX, mat.m_MinMipDimsY));
        pbrAttr.baseColor *= albedoSample.xyz;
        pbrAttr.alpha *= albedoSample.w;
    }

    pbrAttr.roughness = mat.m_RoughnessMetallic.x;
    if ((mat.m_TextureFlags & srrhi::CommonConsts::TEXFLAG_ROUGHNESS_METALLIC) != 0)
    {
        pbrAttr.roughness = SampleBindlessStreamedTextureLevel(mat.m_RoughnessMetallicTextureIndex, mat.m_RoughnessSamplerIndex,
                                                              mat.m_RoughnessMinMipIndex, attr.m_Uv, lod,
                                                              uint2(mat.m_MinMipDimsX, mat.m_MinMipDimsY)).g;
    }

    pbrAttr.roughness = max(pbrAttr.roughness, 0.04f);
    
    pbrAttr.metallic = mat.m_RoughnessMetallic.y;
    if ((mat.m_TextureFlags & srrhi::CommonConsts::TEXFLAG_ROUGHNESS_METALLIC) != 0)
    {
        pbrAttr.metallic = SampleBindlessStreamedTextureLevel(mat.m_RoughnessMetallicTextureIndex, mat.m_RoughnessSamplerIndex,
                                                             mat.m_RoughnessMinMipIndex, attr.m_Uv, lod,
                                                             uint2(mat.m_MinMipDimsX, mat.m_MinMipDimsY)).b;
    }

    pbrAttr.emissive = EvalEmissive(mat, attr.m_Uv, lod);

    // Normal (from normal map when available)
    if ((mat.m_TextureFlags & srrhi::CommonConsts::TEXFLAG_NORMAL) != 0)
    {
        float2 normalSample = SampleBindlessStreamedTextureLevel(mat.m_NormalTextureIndex, mat.m_NormalSamplerIndex,
                                                                mat.m_NormalMinMipIndex, attr.m_Uv, lod,
                                                                uint2(mat.m_MinMipDimsX, mat.m_MinMipDimsY)).xy;
        pbrAttr.normal = TransformNormalWithTBN(normalSample, attr.m_WorldNormal, attr.m_WorldTangent, attr.m_TangentSign);
    }
    else
    {
        pbrAttr.normal = normalize(attr.m_WorldNormal);
    }

    return pbrAttr;
}

#endif // RAYTRACING_COMMON_HLSLI
