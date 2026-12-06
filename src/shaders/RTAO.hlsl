// RTAO compute passes: ray trace, temporal reprojection, variance, blend, A-trous, disocclusion,
// bilateral upsample and debug resolve. The scene is traced with inline ray queries, matching the
// path tracer and SHARC, so no RTPSO or shader table is involved.

#include "Common.hlsli"
#include "CommonLighting.hlsli"
#include "RaytracingCommon.hlsli"
#include "srrhi/hlsl/RTAO.hlsli"

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

static float LinearizeDepth(srrhi::RTAOConstants c, float depth)
{
    float4 view = MatrixMultiply(float4(0.0f, 0.0f, depth, 1.0f), c.m_View.m_MatClipToView);
    return view.z / view.w;
}

static float3 DecodePackedNormal(uint packed)
{
    float2 oct = float2(float(packed & 0xffffu), float(packed >> 16u)) / 65535.0f;
    return DecodeNormal(oct);
}

static uint EncodePackedNormal(float3 n)
{
    float2 oct = saturate(EncodeNormal(n));
    uint2 q = (uint2)(oct * 65535.0f + 0.5f);
    return (q.x & 0xffffu) | (q.y << 16u);
}

static float DepthWeight(float z0, float z1, float sigma)
{
    return exp(-abs(z0 - z1) / max(sigma * max(z0, 1e-4f), 1e-4f));
}

static float NormalWeight(float3 n0, float3 n1, float sigma)
{
    return pow(saturate(dot(n0, n1)), sigma);
}

static float AOFromHit(srrhi::RTAOConstants c, float tHit, float3 albedo)
{
    if (tHit <= 0.0f)
        return 1.0f;

    float occ = 1.0f;
    if (c.m_FalloffDecay > 0.0f)
    {
        float t = tHit / max(c.m_MaxTheoreticalRayLength, 1e-4f);
        occ = exp(-c.m_FalloffDecay * t * t);
    }

    float ao = 1.0f - (1.0f - c.m_MinAmbient) * occ;
    if (c.m_ApproximateInterreflections != 0u)
    {
        float rho = c.m_DiffuseReflectanceScale * Luminance(albedo);
        ao = ao / max(1.0f - rho * (1.0f - ao), 1e-3f);
    }

    return saturate(ao);
}

// ---------------------------------------------------------------------------
// Ray trace
// ---------------------------------------------------------------------------

static const srrhi::RTAOConstants                     g_RayConst       = srrhi::RTAORayTraceInputs::GetConst();
static const Texture2D<float>                         g_RayDepth       = srrhi::RTAORayTraceInputs::GetDepth();
static const Texture2D<float2>                        g_RayNormals     = srrhi::RTAORayTraceInputs::GetNormals();
static const Texture2D<float4>                        g_RayAlbedo      = srrhi::RTAORayTraceInputs::GetAlbedo();
static const Texture2D<float4>                        g_RayBlueNoise   = srrhi::RTAORayTraceInputs::GetBlueNoise();
static const RaytracingAccelerationStructure          g_RaySceneAS     = srrhi::RTAORayTraceInputs::GetSceneAS();
static const StructuredBuffer<srrhi::PerInstanceData> g_RayInstances   = srrhi::RTAORayTraceInputs::GetInstances();
static const StructuredBuffer<srrhi::MeshData>        g_RayMeshData    = srrhi::RTAORayTraceInputs::GetMeshData();
static const StructuredBuffer<srrhi::MaterialConstants> g_RayMaterials = srrhi::RTAORayTraceInputs::GetMaterials();
static const StructuredBuffer<uint>                   g_RayIndices     = srrhi::RTAORayTraceInputs::GetIndices();
static const StructuredBuffer<srrhi::VertexQuantized> g_RayVertices    = srrhi::RTAORayTraceInputs::GetVertices();
static RWTexture2D<float>                             g_RayRawAO       = srrhi::RTAORayTraceInputs::GetRawAO();
static RWTexture2D<float>                             g_RayHitDistance = srrhi::RTAORayTraceInputs::GetHitDistance();
static RWTexture2D<float>                             g_RayLinearDepth = srrhi::RTAORayTraceInputs::GetLinearDepth();
static RWTexture2D<uint>                              g_RayNormalHistory = srrhi::RTAORayTraceInputs::GetNormalHistory();
static RWTexture2D<float>                             g_RayDepthHistory = srrhi::RTAORayTraceInputs::GetDepthHistory();

[numthreads(8, 4, 1)]
void RTAORayTrace_CSMain(uint2 dtid : SV_DispatchThreadID)
{
    if (any(dtid >= g_RayConst.m_RenderSize))
        return;

    uint2 fullPixel = min(dtid * g_RayConst.m_Scale, g_RayConst.m_DisplaySize - 1u);
    float depth = g_RayDepth.Load(int3(fullPixel, 0));

    if (depth <= 0.0f)
    {
        g_RayRawAO[dtid] = 1.0f;
        g_RayHitDistance[dtid] = 0.0f;
        g_RayLinearDepth[dtid] = 0.0f;
        g_RayNormalHistory[dtid] = 0u;
        g_RayDepthHistory[dtid] = 0.0f;
        return;
    }

    float2 uv = (float2(dtid) + 0.5f) / float2(g_RayConst.m_RenderSize);
    float3 worldPos = ReconstructWorldPos(uv, depth, g_RayConst.m_View.m_MatClipToWorld);
    float linearZ = LinearizeDepth(g_RayConst, depth);
    float3 N = DecodeNormal(g_RayNormals.Load(int3(fullPixel, 0)));

    float4 rnd = SampleBlueNoise(g_RayBlueNoise, dtid, g_RayConst.m_FrameIndex);
    float3 dir = SampleHemisphereCosine(rnd.xy, N);

    RayDesc ray;
    ray.Origin = worldPos + N * max(g_RayConst.m_RayBias,
                                    1e-4f * length(worldPos - g_RayConst.m_CameraPos.xyz));
    ray.Direction = dir;
    ray.TMin = 0.0f;
    ray.TMax = g_RayConst.m_RayLength;

    float tHit = 0.0f;
    if (g_RayConst.m_CbQuality != 0u)
    {
        RNG rng = InitRNG(dtid, g_RayConst.m_FrameIndex);
        RayHitInfo hit;
        if (TraceRayStandard(ray, rng, hit, g_RaySceneAS, g_RayInstances, g_RayMeshData,
                             g_RayMaterials, g_RayIndices, g_RayVertices))
        {
            tHit = hit.m_RayT;
        }
    }
    else
    {
        RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
        q.TraceRayInline(g_RaySceneAS, RAY_FLAG_CULL_NON_OPAQUE, 0xFF, ray);
        while (q.Proceed()) {}
        if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            tHit = q.CommittedRayT();
    }

    float3 albedo = g_RayAlbedo.Load(int3(fullPixel, 0)).rgb;
    g_RayRawAO[dtid] = AOFromHit(g_RayConst, tHit, albedo);
    g_RayHitDistance[dtid] = tHit;
    g_RayLinearDepth[dtid] = linearZ;
    g_RayNormalHistory[dtid] = EncodePackedNormal(N);
    g_RayDepthHistory[dtid] = linearZ;
}

// ---------------------------------------------------------------------------
// Temporal reprojection
// ---------------------------------------------------------------------------

static const srrhi::RTAOConstants g_TempConst            = srrhi::RTAOTemporalInputs::GetConst();
static const Texture2D<float>     g_TempRawAO            = srrhi::RTAOTemporalInputs::GetRawAO();
static const Texture2D<float>     g_TempLinearDepth      = srrhi::RTAOTemporalInputs::GetLinearDepth();
static const Texture2D<uint>      g_TempCurrentNormal    = srrhi::RTAOTemporalInputs::GetCurrentNormal();
static const Texture2D<float2>    g_TempMotion           = srrhi::RTAOTemporalInputs::GetMotion();
static const Texture2D<float>     g_TempHistoryAO        = srrhi::RTAOTemporalInputs::GetHistoryAO();
static const Texture2D<float>     g_TempHistoryMoment    = srrhi::RTAOTemporalInputs::GetHistoryMoment();
static const Texture2D<uint>      g_TempHistoryTspp      = srrhi::RTAOTemporalInputs::GetHistoryTspp();
static const Texture2D<uint>      g_TempHistoryNormal    = srrhi::RTAOTemporalInputs::GetHistoryNormal();
static const Texture2D<float>     g_TempHistoryDepth     = srrhi::RTAOTemporalInputs::GetHistoryDepth();
static RWTexture2D<float>         g_TempReprojectedAO    = srrhi::RTAOTemporalInputs::GetReprojectedAO();
static RWTexture2D<float>         g_TempReprojectedMoment= srrhi::RTAOTemporalInputs::GetReprojectedMoment();
static RWTexture2D<uint>          g_TempReprojectedTspp  = srrhi::RTAOTemporalInputs::GetReprojectedTspp();
static RWTexture2D<float>         g_TempValidity         = srrhi::RTAOTemporalInputs::GetValidity();

[numthreads(8, 8, 1)]
void RTAOTemporalReproject_CSMain(uint2 dtid : SV_DispatchThreadID)
{
    if (any(dtid >= g_TempConst.m_RenderSize))
        return;

    g_TempReprojectedAO[dtid] = 0.0f;
    g_TempReprojectedMoment[dtid] = 0.0f;
    g_TempReprojectedTspp[dtid] = 0u;
    g_TempValidity[dtid] = 0.0f;

    float z0 = g_TempLinearDepth.Load(int3(dtid, 0));
    if (z0 <= 0.0f || g_TempConst.m_HistoryValid == 0u)
        return;

    float2 renderSize = float2(g_TempConst.m_RenderSize);
    float2 fullPixel = float2(dtid * g_TempConst.m_Scale) + 0.5f * g_TempConst.m_Scale;
    float2 motion = g_TempMotion.Load(int3(min((uint2)fullPixel, g_TempConst.m_DisplaySize - 1u), 0));
    float2 prevAO = (fullPixel + motion) / float2(g_TempConst.m_Scale, g_TempConst.m_Scale);

    if (any(prevAO < 0.0f) || any(prevAO >= renderSize))
        return;

    uint2 prevAOInt = min((uint2)prevAO, g_TempConst.m_RenderSize - 1u);
    uint prevTspp = g_TempHistoryTspp.Load(int3(prevAOInt, 0));
    if (prevTspp == 0u)
        return;

    float3 n0 = DecodePackedNormal(g_TempCurrentNormal.Load(int3(dtid, 0)));
    float2 base = floor(prevAO - 0.5f);
    float2 f = prevAO - 0.5f - base;
    float bilinear[4] = { (1.0f - f.x) * (1.0f - f.y), f.x * (1.0f - f.y),
                          (1.0f - f.x) * f.y, f.x * f.y };

    float sumW = 0.0f;
    float sumAO = 0.0f;
    float sumMoment = 0.0f;
    float sumTspp = 0.0f;

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        int2 o = int2(i & 1, i >> 1);
        int2 p = int2(base) + o;
        if (any(p < 0) || any(p >= int2(g_TempConst.m_RenderSize)))
            continue;

        uint pTspp = g_TempHistoryTspp.Load(int3(p, 0));
        if (pTspp == 0u)
            continue;

        float z1 = g_TempHistoryDepth.Load(int3(p, 0));
        float3 n1 = DecodePackedNormal(g_TempHistoryNormal.Load(int3(p, 0)));
        float w = bilinear[i] * DepthWeight(z0, z1, g_TempConst.m_DepthSigma) *
                  NormalWeight(n0, n1, g_TempConst.m_NormalSigma);
        if (w <= 0.0f)
            continue;

        sumW += w;
        sumAO += w * g_TempHistoryAO.Load(int3(p, 0));
        sumMoment += w * g_TempHistoryMoment.Load(int3(p, 0));
        sumTspp += w * float(pTspp);
    }

    if (sumW < 1e-3f)
        return;

    g_TempReprojectedAO[dtid] = sumAO / sumW;
    g_TempReprojectedMoment[dtid] = sumMoment / sumW;
    g_TempReprojectedTspp[dtid] = (uint)round(sumTspp / sumW);
    g_TempValidity[dtid] = 1.0f;
}

// ---------------------------------------------------------------------------
// Variance
// ---------------------------------------------------------------------------

static const srrhi::RTAOConstants g_VarConst            = srrhi::RTAOVarianceInputs::GetConst();
static const Texture2D<float>     g_VarRawAO            = srrhi::RTAOVarianceInputs::GetRawAO();
static const Texture2D<float>     g_VarLinearDepth      = srrhi::RTAOVarianceInputs::GetLinearDepth();
static const Texture2D<uint>      g_VarCurrentNormal    = srrhi::RTAOVarianceInputs::GetCurrentNormal();
static const Texture2D<float>     g_VarReprojectedAO    = srrhi::RTAOVarianceInputs::GetReprojectedAO();
static const Texture2D<float>     g_VarReprojectedMoment= srrhi::RTAOVarianceInputs::GetReprojectedMoment();
static const Texture2D<uint>      g_VarReprojectedTspp  = srrhi::RTAOVarianceInputs::GetReprojectedTspp();
static RWTexture2D<float>         g_VarVariance         = srrhi::RTAOVarianceInputs::GetVariance();

[numthreads(8, 8, 1)]
void RTAOVariance_CSMain(uint2 dtid : SV_DispatchThreadID)
{
    if (any(dtid >= g_VarConst.m_RenderSize))
        return;

    float z0 = g_VarLinearDepth.Load(int3(dtid, 0));
    float3 n0 = DecodePackedNormal(g_VarCurrentNormal.Load(int3(dtid, 0)));
    float mean = 0.0f;
    float meanSq = 0.0f;
    float wsum = 0.0f;

    [unroll]
    for (int y = -2; y <= 2; ++y)
    {
        [unroll]
        for (int x = -2; x <= 2; ++x)
        {
            int2 p = int2(dtid) + int2(x, y);
            p = clamp(p, int2(0, 0), int2(g_VarConst.m_RenderSize) - 1);
            float z1 = g_VarLinearDepth.Load(int3(p, 0));
            float3 n1 = DecodePackedNormal(g_VarCurrentNormal.Load(int3(p, 0)));
            float w = DepthWeight(z0, z1, g_VarConst.m_DepthSigma) *
                      NormalWeight(n0, n1, g_VarConst.m_NormalSigma);
            float v = g_VarRawAO.Load(int3(p, 0));
            mean += w * v;
            meanSq += w * v * v;
            wsum += w;
        }
    }

    float varSpatial = 0.0f;
    if (wsum > 1e-4f)
    {
        mean /= wsum;
        meanSq /= wsum;
        varSpatial = max(meanSq - mean * mean, 0.0f);
    }

    float var = varSpatial;
    uint tspp = g_VarReprojectedTspp.Load(int3(dtid, 0));
    if (tspp >= 4u && g_VarConst.m_HistoryValid != 0u)
    {
        float rao = g_VarReprojectedAO.Load(int3(dtid, 0));
        float rm = g_VarReprojectedMoment.Load(int3(dtid, 0));
        float varTemporal = max(rm - rao * rao, 0.0f);
        var = lerp(varSpatial, varTemporal, 0.5f);
    }

    g_VarVariance[dtid] = var;
}

// ---------------------------------------------------------------------------
// Temporal blend
// ---------------------------------------------------------------------------

static const srrhi::RTAOConstants g_BlendConst            = srrhi::RTAOBlendInputs::GetConst();
static const Texture2D<float>     g_BlendRawAO            = srrhi::RTAOBlendInputs::GetRawAO();
static const Texture2D<float>     g_BlendReprojectedAO    = srrhi::RTAOBlendInputs::GetReprojectedAO();
static const Texture2D<float>     g_BlendReprojectedMoment= srrhi::RTAOBlendInputs::GetReprojectedMoment();
static const Texture2D<uint>      g_BlendReprojectedTspp  = srrhi::RTAOBlendInputs::GetReprojectedTspp();
static const Texture2D<float>     g_BlendVariance         = srrhi::RTAOBlendInputs::GetVariance();
static RWTexture2D<float>         g_BlendTemporalAO       = srrhi::RTAOBlendInputs::GetTemporalAO();
static RWTexture2D<float>         g_BlendOutMoment        = srrhi::RTAOBlendInputs::GetOutMoment();
static RWTexture2D<uint>          g_BlendOutTspp          = srrhi::RTAOBlendInputs::GetOutTspp();

[numthreads(8, 8, 1)]
void RTAOTemporalBlend_CSMain(uint2 dtid : SV_DispatchThreadID)
{
    if (any(dtid >= g_BlendConst.m_RenderSize))
        return;

    float raw = g_BlendRawAO.Load(int3(dtid, 0));
    uint tspp = g_BlendReprojectedTspp.Load(int3(dtid, 0));

    if (g_BlendConst.m_HistoryValid == 0u || tspp == 0u)
    {
        g_BlendTemporalAO[dtid] = raw;
        g_BlendOutMoment[dtid] = raw * raw;
        g_BlendOutTspp[dtid] = 1u;
        return;
    }

    float histAO = g_BlendReprojectedAO.Load(int3(dtid, 0));
    float histMoment = g_BlendReprojectedMoment.Load(int3(dtid, 0));
    float var = g_BlendVariance.Load(int3(dtid, 0));
    float sigma = sqrt(max(var, 0.0f));

    float lo = histAO - g_BlendConst.m_StdDevGamma * sigma - g_BlendConst.m_MinStdDev;
    float hi = histAO + g_BlendConst.m_StdDevGamma * sigma + g_BlendConst.m_MinStdDev;
    float current = clamp(raw, lo, hi);
    float alpha = max(1.0f / (float(tspp) + 1.0f), g_BlendConst.m_TemporalAlphaMin);

    g_BlendTemporalAO[dtid] = saturate(lerp(histAO, current, alpha));
    g_BlendOutMoment[dtid] = lerp(histMoment, raw * raw, alpha);
    g_BlendOutTspp[dtid] = min(tspp + 1u, g_BlendConst.m_MaxTspp);
}

// ---------------------------------------------------------------------------
// A-trous spatial filter
// ---------------------------------------------------------------------------

static const srrhi::RTAOConstants g_SpatialConst         = srrhi::RTAOSpatialInputs::GetConst();
static const srrhi::RTAOSpatialPC g_SpatialPC            = srrhi::RTAOSpatialInputs::GetPC();
static const Texture2D<float>     g_SpatialInputAO       = srrhi::RTAOSpatialInputs::GetInputAO();
static const Texture2D<float>     g_SpatialVariance      = srrhi::RTAOSpatialInputs::GetVariance();
static const Texture2D<float>     g_SpatialLinearDepth   = srrhi::RTAOSpatialInputs::GetLinearDepth();
static const Texture2D<uint>      g_SpatialCurrentNormal = srrhi::RTAOSpatialInputs::GetCurrentNormal();
static const Texture2D<float>     g_SpatialHitDistance   = srrhi::RTAOSpatialInputs::GetHitDistance();
static const Texture2D<uint>      g_SpatialTspp          = srrhi::RTAOSpatialInputs::GetTspp();
static RWTexture2D<float>         g_SpatialOutputAO      = srrhi::RTAOSpatialInputs::GetOutputAO();

[numthreads(8, 8, 1)]
void RTAOSpatialFilter_CSMain(uint2 dtid : SV_DispatchThreadID)
{
    if (any(dtid >= g_SpatialConst.m_RenderSize))
        return;

    float z0 = g_SpatialLinearDepth.Load(int3(dtid, 0));
    if (z0 <= 0.0f)
    {
        g_SpatialOutputAO[dtid] = 1.0f;
        return;
    }

    float3 n0 = DecodePackedNormal(g_SpatialCurrentNormal.Load(int3(dtid, 0)));
    float var0 = g_SpatialVariance.Load(int3(dtid, 0));
    float centerAO = g_SpatialInputAO.Load(int3(dtid, 0));
    int step = 1 << int(g_SpatialPC.m_Iteration);
    float sigma2 = max(g_SpatialConst.m_SpatialSigma * g_SpatialConst.m_SpatialSigma, 1e-4f);
    float luminanceScale = g_SpatialConst.m_LuminanceSigma * sqrt(max(var0, 0.0f)) + 1e-4f;

    float sum = 0.0f;
    float wsum = 0.0f;

    [unroll]
    for (int y = -2; y <= 2; ++y)
    {
        [unroll]
        for (int x = -2; x <= 2; ++x)
        {
            int2 p = int2(dtid) + int2(x, y) * step;
            p = clamp(p, int2(0, 0), int2(g_SpatialConst.m_RenderSize) - 1);
            float z1 = g_SpatialLinearDepth.Load(int3(p, 0));
            float3 n1 = DecodePackedNormal(g_SpatialCurrentNormal.Load(int3(p, 0)));
            float ao = g_SpatialInputAO.Load(int3(p, 0));

            float spatial = exp(-float(x * x + y * y) / (2.0f * sigma2));
            float wz = DepthWeight(z0, z1, g_SpatialConst.m_DepthSigma);
            float wn = NormalWeight(n0, n1, g_SpatialConst.m_NormalSigma);
            float wl = exp(-abs(centerAO - ao) / luminanceScale);
            float w = spatial * wz * wn * wl;

            sum += w * ao;
            wsum += w;
        }
    }

    g_SpatialOutputAO[dtid] = saturate(wsum > 1e-4f ? sum / wsum : centerAO);
}

// ---------------------------------------------------------------------------
// Disocclusion blur
// ---------------------------------------------------------------------------

static const srrhi::RTAOConstants g_DisoccConst          = srrhi::RTAODisocclusionInputs::GetConst();
static const Texture2D<float>     g_DisoccInputAO        = srrhi::RTAODisocclusionInputs::GetInputAO();
static const Texture2D<float>     g_DisoccLinearDepth    = srrhi::RTAODisocclusionInputs::GetLinearDepth();
static const Texture2D<uint>      g_DisoccCurrentNormal  = srrhi::RTAODisocclusionInputs::GetCurrentNormal();
static const Texture2D<uint>      g_DisoccTspp           = srrhi::RTAODisocclusionInputs::GetTspp();
static RWTexture2D<float>         g_DisoccOutputAO       = srrhi::RTAODisocclusionInputs::GetOutputAO();

[numthreads(8, 8, 1)]
void RTAODisocclusionBlur_CSMain(uint2 dtid : SV_DispatchThreadID)
{
    if (any(dtid >= g_DisoccConst.m_RenderSize))
        return;

    float z0 = g_DisoccLinearDepth.Load(int3(dtid, 0));
    if (z0 <= 0.0f)
    {
        g_DisoccOutputAO[dtid] = 1.0f;
        return;
    }

    uint tspp = g_DisoccTspp.Load(int3(dtid, 0));
    float strength = saturate(exp(-float(tspp) * g_DisoccConst.m_DisocclusionDecay));
    if (strength <= 1e-4f)
    {
        g_DisoccOutputAO[dtid] = g_DisoccInputAO.Load(int3(dtid, 0));
        return;
    }

    float3 n0 = DecodePackedNormal(g_DisoccCurrentNormal.Load(int3(dtid, 0)));
    float centerAO = g_DisoccInputAO.Load(int3(dtid, 0));
    float sum = centerAO;
    float wsum = 1.0f;

    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            if (x == 0 && y == 0)
                continue;

            int2 p = int2(dtid) + int2(x, y);
            p = clamp(p, int2(0, 0), int2(g_DisoccConst.m_RenderSize) - 1);
            float z1 = g_DisoccLinearDepth.Load(int3(p, 0));
            float3 n1 = DecodePackedNormal(g_DisoccCurrentNormal.Load(int3(p, 0)));
            float w = strength * DepthWeight(z0, z1, g_DisoccConst.m_DepthSigma) *
                      NormalWeight(n0, n1, g_DisoccConst.m_NormalSigma);
            sum += w * g_DisoccInputAO.Load(int3(p, 0));
            wsum += w;
        }
    }

    g_DisoccOutputAO[dtid] = saturate(sum / max(wsum, 1e-4f));
}

// ---------------------------------------------------------------------------
// Upsample
// ---------------------------------------------------------------------------

static const srrhi::RTAOConstants g_UpConst              = srrhi::RTAOUpsampleInputs::GetConst();
static const Texture2D<float>     g_UpCoarseAO           = srrhi::RTAOUpsampleInputs::GetCoarseAO();
static const Texture2D<float>     g_UpCoarseLinearDepth  = srrhi::RTAOUpsampleInputs::GetCoarseLinearDepth();
static const Texture2D<uint>      g_UpCoarseNormal       = srrhi::RTAOUpsampleInputs::GetCoarseNormal();
static const Texture2D<float>     g_UpFullDepth          = srrhi::RTAOUpsampleInputs::GetFullDepth();
static const Texture2D<float2>    g_UpFullNormals        = srrhi::RTAOUpsampleInputs::GetFullNormals();
static RWTexture2D<float>         g_UpOutputAO           = srrhi::RTAOUpsampleInputs::GetOutputAO();

[numthreads(8, 8, 1)]
void RTAOUpsample_CSMain(uint2 dtid : SV_DispatchThreadID)
{
    if (any(dtid >= g_UpConst.m_DisplaySize))
        return;

    float fullDepth = g_UpFullDepth.Load(int3(dtid, 0));
    if (fullDepth <= 0.0f)
    {
        g_UpOutputAO[dtid] = 1.0f;
        return;
    }

    float fullZ = LinearizeDepth(g_UpConst, fullDepth);
    float3 fullN = DecodeNormal(g_UpFullNormals.Load(int3(dtid, 0)));

    float2 coarse = (float2(dtid) + 0.5f) / float2(g_UpConst.m_Scale, g_UpConst.m_Scale);
    float2 base = floor(coarse - 0.5f);
    float2 f = coarse - 0.5f - base;
    float bilinear[4] = { (1.0f - f.x) * (1.0f - f.y), f.x * (1.0f - f.y),
                          (1.0f - f.x) * f.y, f.x * f.y };

    float sum = 0.0f;
    float wsum = 0.0f;

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        int2 p = int2(base) + int2(i & 1, i >> 1);
        if (any(p < 0) || any(p >= int2(g_UpConst.m_RenderSize)))
            continue;

        float z1 = g_UpCoarseLinearDepth.Load(int3(p, 0));
        float3 n1 = DecodePackedNormal(g_UpCoarseNormal.Load(int3(p, 0)));
        float w = bilinear[i] * DepthWeight(fullZ, z1, g_UpConst.m_DepthSigma) *
                  NormalWeight(fullN, n1, g_UpConst.m_NormalSigma);
        if (w <= 0.0f)
            continue;

        sum += w * g_UpCoarseAO.Load(int3(p, 0));
        wsum += w;
    }

    if (wsum > 1e-4f)
    {
        g_UpOutputAO[dtid] = saturate(sum / wsum);
    }
    else
    {
        int2 p = clamp(int2(coarse), int2(0, 0), int2(g_UpConst.m_RenderSize) - 1);
        g_UpOutputAO[dtid] = g_UpCoarseAO.Load(int3(p, 0));
    }
}

// ---------------------------------------------------------------------------
// Debug resolve
// ---------------------------------------------------------------------------

static const srrhi::RTAOConstants g_DbgConst              = srrhi::RTAODebugInputs::GetConst();
static const Texture2D<float>     g_DbgRawAO              = srrhi::RTAODebugInputs::GetRawAO();
static const Texture2D<float>     g_DbgDenoisedAO         = srrhi::RTAODebugInputs::GetDenoisedAO();
static const Texture2D<float>     g_DbgHitDistance        = srrhi::RTAODebugInputs::GetHitDistance();
static const Texture2D<uint>      g_DbgTspp               = srrhi::RTAODebugInputs::GetTspp();
static const Texture2D<float>     g_DbgVariance           = srrhi::RTAODebugInputs::GetVariance();
static const Texture2D<float2>    g_DbgFullNormals        = srrhi::RTAODebugInputs::GetFullNormals();
static const Texture2D<float>     g_DbgValidity           = srrhi::RTAODebugInputs::GetValidity();
static RWTexture2D<float4>        g_DbgOutput             = srrhi::RTAODebugInputs::GetDebugOutput();

[numthreads(8, 8, 1)]
void RTAODebugResolve_CSMain(uint2 dtid : SV_DispatchThreadID)
{
    if (any(dtid >= g_DbgConst.m_DisplaySize))
        return;

    uint2 aoPixel = min(dtid / g_DbgConst.m_Scale, g_DbgConst.m_RenderSize - 1u);
    float raw = g_DbgRawAO.Load(int3(aoPixel, 0));
    float denoised = g_DbgDenoisedAO.Load(int3(aoPixel, 0));
    uint view = g_DbgConst.m_DebugView;
    float3 color = denoised.xxx;

    if (view == 2u)
    {
        color = raw.xxx;
    }
    else if (view == 3u)
    {
        float t = saturate(g_DbgHitDistance.Load(int3(aoPixel, 0)) / max(g_DbgConst.m_RayLength, 1e-4f));
        color = float3(t, t, t);
    }
    else if (view == 4u)
    {
        float t = float(g_DbgTspp.Load(int3(aoPixel, 0))) / max(float(g_DbgConst.m_MaxTspp), 1.0f);
        color = float3(t, 1.0f - t, 0.0f);
    }
    else if (view == 5u)
    {
        float v = saturate(g_DbgVariance.Load(int3(aoPixel, 0)) / 0.25f);
        color = float3(v, v, v);
    }
    else if (view == 6u)
    {
        float3 N = DecodeNormal(g_DbgFullNormals.Load(int3(dtid, 0)));
        color = N * 0.5f + 0.5f;
    }
    else if (view == 7u)
    {
        float valid = g_DbgValidity.Load(int3(aoPixel, 0));
        color = valid > 0.5f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
    }
    else if (view == 8u)
    {
        color = float3(1.0f - denoised, 1.0f - denoised, 1.0f - denoised);
    }
    else if (view == 9u)
    {
        float v = (dtid.x < g_DbgConst.m_DisplaySize.x / 2u) ? raw : denoised;
        color = float3(v, v, v);
    }

    g_DbgOutput[dtid] = float4(color, 1.0f);
}
