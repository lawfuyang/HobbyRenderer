#include "RaytracingCommon.hlsli"
#include "CommonLighting.hlsli"
#include "Atmosphere.hlsli"

#include "srrhi/hlsl/PathTracer.hlsli"

static const srrhi::PathTracerConstants g_PathTracer = srrhi::PathTracerInputs::GetPathTracerCB();

static const RaytracingAccelerationStructure            g_SceneAS      = srrhi::PathTracerInputs::GetSceneAS();
static const StructuredBuffer<srrhi::GPULight>          g_Lights       = srrhi::PathTracerInputs::GetLights();
static const StructuredBuffer<srrhi::PerInstanceData>   g_Instances    = srrhi::PathTracerInputs::GetInstances();
static const StructuredBuffer<srrhi::MeshData>          g_MeshData     = srrhi::PathTracerInputs::GetMeshData();
static const StructuredBuffer<srrhi::MaterialConstants> g_Materials    = srrhi::PathTracerInputs::GetMaterials();
static const StructuredBuffer<uint>                     g_Indices      = srrhi::PathTracerInputs::GetIndices();
static const StructuredBuffer<srrhi::VertexQuantized>   g_Vertices     = srrhi::PathTracerInputs::GetVertices();
static RWTexture2D<float4>                              g_Output       = srrhi::PathTracerInputs::GetOutput();
static RWTexture2D<float4>                              g_Accumulation = srrhi::PathTracerInputs::GetAccumulation();
static const StructuredBuffer<uint2>                    g_EmissiveTriangleLights = srrhi::PathTracerInputs::GetEmissiveTriangleLights();
static const StructuredBuffer<float2>                   g_EmissiveTriangleAlias  = srrhi::PathTracerInputs::GetEmissiveTriangleAlias();

// Cap on what one indirect sample may deliver. A path that survives several narrow specular scatters
// arrives with a large throughput, and one that then finds a lamp hands over that lamp's whole radiance in
// a single sample: measured at frame 300, 4 946 pixels per frame take such a sample above 10 (peaks near
// 800) where their neighbours average 0.01 - the coloured speckle left once the emissive-triangle sample
// below has removed the ordinary ones. Capping is biased on purpose, the same trade the reference renderers'
// firefly clamps make; direct light and a lamp seen by the camera are not capped.
static const float kIndirectRadianceCap = 4.0f;

// ─── Transmissive BSDF Helpers ───────────────────────────────────────────────
// Evaluates the exact dielectric Fresnel reflectance (unpolarized).
// Based on RTXPT Fresnel.hlsli / pbr-book §8.2.
// eta       = etaI / etaT  (e.g. 1.0 / IOR for air-to-glass)
// cosThetaI = cosine of angle between surface normal and incident direction (> 0)
// cosThetaT = [out] cosine of refracted angle (set to 0 for total internal reflection)
// returns   fractional energy that is reflected [0, 1]
float EvalFresnelDielectric(float eta, float cosThetaI, out float cosThetaT)
{
    if (cosThetaI < 0.0f)
    {
        eta       = 1.0f / eta;
        cosThetaI = -cosThetaI;
    }
    float sinThetaTSq = eta * eta * (1.0f - cosThetaI * cosThetaI);
    if (sinThetaTSq >= 1.0f)            // total internal reflection
    {
        cosThetaT = 0.0f;
        return 1.0f;
    }
    cosThetaT  = sqrt(max(0.0f, 1.0f - sinThetaTSq));
    float Rs   = (eta * cosThetaI - cosThetaT) / (eta * cosThetaI + cosThetaT);
    float Rp   = (eta * cosThetaT - cosThetaI) / (eta * cosThetaT + cosThetaI);
    return 0.5f * (Rs * Rs + Rp * Rp);
}

// Beer-Lambert transmittance over a ray segment of length `dist`.
// sigmaA = absorption coefficient,  sigmaS = scattering coefficient (both per-unit-length).
float3 EvalTransmittance(float3 sigmaA, float3 sigmaS, float dist)
{
    return exp(-(sigmaA + sigmaS) * dist);
}

// ─── Emissive-Triangle Candidates ────────────────────────────────────────────
// The scene's lamps are tens of thousands of triangles that emit at wildly different powers, so a uniformly
// picked one almost never lands on a lamp: on Bistro 76 248 triangles are emissive and the pendant lamps that
// light the room are a few hundred of them. The host therefore builds an alias table over
// luminance x world area (m_EmissiveTriangleSelectionTotal is its total), and the picks below draw from it.
//
// The world area cancels in the solid-angle density of a pick: P(triangle) = luminance * area / total, spread
// over the triangle's area and projected gives luminance * distance^2 / (total * cosLight). So the shader only
// ever needs a triangle's luminance, never its area, at either end of the technique.
float EmissiveLuminance(float3 emissiveFactor)
{
    return dot(emissiveFactor, float3(0.2126f, 0.7152f, 0.0722f));
}

// A point drawn on one emissive triangle, before any shading point has been chosen: everything both the light
// strategy and the tile's candidate pool need, and nothing that depends on where it is seen from.
struct EmissiveCandidate
{
    uint   m_Instance;
    float3 m_Point;      // world-space sampled point on the emitter
    float3 m_Normal;     // world-space unit normal of that triangle
    float2 m_Uv;         // emissive map coordinate of the point
    float  m_Luminance;  // emissive factor luminance; 0 marks an empty slot
};

// Draw one candidate from the alias table. The point is sampled uniformly on the triangle's area.
bool DrawEmissiveCandidate(float2 uSelect, float2 uPoint, out EmissiveCandidate candidate)
{
    candidate = (EmissiveCandidate)0;

    const uint count = g_PathTracer.m_EmissiveTriangleLightCount;
    if (count == 0 || g_PathTracer.m_EmissiveTriangleSelectionTotal <= 0.0f)
        return false;

    // NextFloat can return exactly 1.0, so the bin is clamped rather than truncated alone. The fractional part
    // of the same uniform decides between the bin and its alias, so one random number pays for the pick.
    const float scaled = uSelect.x * float(count);
    const uint bin = min((uint)scaled, count - 1);
    const float2 alias = g_EmissiveTriangleAlias[bin];
    const uint triangleIndex = (scaled - float(bin)) < alias.x ? bin : (uint)alias.y;
    const uint2 light = g_EmissiveTriangleLights[triangleIndex];

    const srrhi::PerInstanceData instance = g_Instances[light.x];
    const srrhi::MeshData mesh            = g_MeshData[instance.m_MeshDataIndex];
    const srrhi::MaterialConstants mat    = g_Materials[instance.m_MaterialIndex];
    const TriangleVertices tv = GetTriangleVertices(light.y, 0, mesh, g_Indices, g_Vertices);

    const float3 p0 = mul(float4(tv.v0.m_Pos, 1.0f), instance.m_World).xyz;
    const float3 p1 = mul(float4(tv.v1.m_Pos, 1.0f), instance.m_World).xyz;
    const float3 p2 = mul(float4(tv.v2.m_Pos, 1.0f), instance.m_World).xyz;

    const float3 doubleAreaNormal = cross(p1 - p0, p2 - p0);
    const float area = 0.5f * length(doubleAreaNormal);
    if (area <= 0.0f)
        return false;

    const float3 bary = sampleTriangle(uPoint);
    candidate.m_Instance  = light.x;
    candidate.m_Point     = p0 * bary.x + p1 * bary.y + p2 * bary.z;
    candidate.m_Normal    = doubleAreaNormal / (2.0f * area);
    candidate.m_Uv        = tv.v0.m_Uv * bary.x + tv.v1.m_Uv * bary.y + tv.v2.m_Uv * bary.z;
    candidate.m_Luminance = EmissiveLuminance(mat.m_EmissiveFactor.xyz);
    return candidate.m_Luminance > 0.0f;
}

// Solid-angle density the light strategy gives the direction from `surfacePos` to `candidate`, and the cosine
// between the emitter and that direction (0 when the emitter faces away). Needs no triangle area: see above.
float EmissiveLightPdf(EmissiveCandidate candidate, float3 surfacePos, out float3 toLight, out float dist,
                       out float cosLight)
{
    toLight = candidate.m_Point - surfacePos;
    dist    = length(toLight);
    if (dist <= 0.0f)
    {
        toLight  = float3(0.0f, 0.0f, 0.0f);
        cosLight = 0.0f;
        return 0.0f;
    }
    toLight /= dist;

    // An emitter emits from one side only.
    cosLight = dot(candidate.m_Normal, -toLight);
    if (cosLight <= 0.0f)
        return 0.0f;

    return candidate.m_Luminance * (dist * dist) / (g_PathTracer.m_EmissiveTriangleSelectionTotal * cosLight);
}

// One emissive triangle is picked from the alias table and a point sampled uniformly on it. `radiance` is what
// EvaluateDirectLight needs to reproduce the same light the surface would deliver: the emitted radiance scaled
// by the inverse selection density. `pdf` is the density the strategy gave the direction, for the MIS weight.
bool SampleEmissiveTriangle(float2 uSelect, float2 uPoint, float3 surfacePos,
                            out float3 L, out float3 radiance, out float dist, out float pdf)
{
    L        = float3(0.0f, 0.0f, 0.0f);
    radiance = float3(0.0f, 0.0f, 0.0f);
    dist     = 0.0f;
    pdf      = 0.0f;

    EmissiveCandidate candidate;
    if (!DrawEmissiveCandidate(uSelect, uPoint, candidate))
        return false;

    float cosLight;
    pdf = EmissiveLightPdf(candidate, surfacePos, L, dist, cosLight);
    if (pdf <= 0.0f)
        return false;

    const srrhi::MaterialConstants mat = g_Materials[g_Instances[candidate.m_Instance].m_MaterialIndex];
    const float selectionTotal = g_PathTracer.m_EmissiveTriangleSelectionTotal;
    radiance = EvalEmissive(mat, candidate.m_Uv) *
               (cosLight * selectionTotal / (candidate.m_Luminance * (dist * dist)));
    return any(radiance > 0.0f);
}

// The density the emissive-triangle strategy gives a direction along a ray that hit an emissive surface: the
// same expression SampleEmissiveTriangle inverts, evaluated on the triangle the ray actually hit. Needs only
// that triangle's own geometry and material -- no lookup in the light list.
bool EmissiveHitPdf(uint primitiveIndex, srrhi::MeshData mesh, float3 emissiveFactor, float3 rayDirection,
                    float rayT, float4x4 world, out float pdf)
{
    pdf = 0.0f;

    const float selectionTotal = g_PathTracer.m_EmissiveTriangleSelectionTotal;
    if (g_PathTracer.m_EmissiveTriangleLightCount == 0 || selectionTotal <= 0.0f || rayT <= 0.0f)
        return false;

    const float luminance = EmissiveLuminance(emissiveFactor);
    if (luminance <= 0.0f)
        return false;

    const TriangleVertices tv = GetTriangleVertices(primitiveIndex, 0, mesh, g_Indices, g_Vertices);
    const float3 p0 = mul(float4(tv.v0.m_Pos, 1.0f), world).xyz;
    const float3 p1 = mul(float4(tv.v1.m_Pos, 1.0f), world).xyz;
    const float3 p2 = mul(float4(tv.v2.m_Pos, 1.0f), world).xyz;

    const float3 doubleAreaNormal = cross(p1 - p0, p2 - p0);
    const float area = 0.5f * length(doubleAreaNormal);
    if (area <= 0.0f)
        return false;

    const float cosLight = dot(doubleAreaNormal / (2.0f * area), -rayDirection);
    if (cosLight <= 0.0f)
        return false;

    pdf = luminance * (rayT * rayT) / (selectionTotal * cosLight);
    return true;
}

// Density of the BSDF strategy for a direction, lobe-selection probability included, so a surface can be
// compared against the light strategy on the same footing.
float BsdfPdf(float3 N, float3 V, float3 L, float roughness, float specProb)
{
    const float NdotL = saturate(dot(N, L));
    const float NdotV = saturate(dot(N, V));
    if (NdotL <= 0.0f || NdotV <= 0.0f)
        return 0.0f;

    const float diffusePdf = NdotL / srrhi::CommonConsts::PI;
    const float3 H = normalize(V + L);
    const float specularPdf = G1_Smith(roughness, NdotV) * D_GGX(saturate(dot(N, H)), roughness) / (4.0f * NdotV);
    return (1.0f - specProb) * diffusePdf + specProb * specularPdf;
}

// Balance-heuristic MIS weight: the share of the estimate one strategy owns when the other has density
// `otherPdf`. Both strategies are always evaluated, so their weights sum to one and the pair is unbiased.
float MisBalance(float pdf, float otherPdf)
{
    const float sum = pdf + otherPdf;
    return sum > 0.0f ? pdf / sum : 0.0f;
}

// Scales a colour down to `cap` by its average, so a capped sample keeps its hue (capping the largest
// channel would push a warm sample towards blue).
float3 ClampIndirectRadiance(float3 radiance, float cap)
{
    const float average = (radiance.r + radiance.g + radiance.b) * (1.0f / 3.0f);
    return average > cap ? radiance * (cap / average) : radiance;
}

// ─── Resampled Emissive Direct Lighting ──────────────────────────────────────
// One 16x16 dispatch tile pools the emissive candidates its 256 pixels draw (kCandidatesPerThread each) and
// every pixel then resamples over the whole pool instead of over the single light a lone strategy would have
// picked: kPoolSize candidates per pixel for the price of kCandidatesPerThread draws and one shadow ray.
//
// This is the spatial half of ReSTIR, and it is exact: the candidates of every pixel are drawn from the same
// selection distribution - the alias table does not depend on the shading point - so resampling over another
// pixel's candidates is still resampling from that distribution, and a pixel's estimate stays unbiased whatever
// pool it draws on. What the pool adds is resolution on which emitter and which point on it, which is exactly
// where the variance was: 76 248 candidates per bounce against 512 that one tile can look at.
//
// The temporal half is not duplicated here. The accumulation buffer already averages every frame's estimate of
// a pixel, which is what reusing a reservoir from the previous frame would add, without making consecutive
// frames correlated.
static const uint kCandidatesPerThread = 2;
static const uint kPoolTileSize        = 16;
static const uint kPoolSize            = kCandidatesPerThread * kPoolTileSize * kPoolTileSize;
static const uint kPoolTileThreads     = kPoolTileSize * kPoolTileSize;

groupshared EmissiveCandidate g_CandidatePool[kPoolSize];

// Fills this thread's slots. An empty slot (luminance 0) weighs nothing in the resampling, so a thread that
// draws nothing - no emitters in the scene at all - takes part without contributing.
void DrawCandidatePoolSlots(uint threadIndex, inout RNG rng)
{
    for (uint i = 0; i < kCandidatesPerThread; ++i)
    {
        EmissiveCandidate candidate;
        DrawEmissiveCandidate(NextFloat2(rng), NextFloat2(rng), candidate);
        g_CandidatePool[threadIndex * kCandidatesPerThread + i] = candidate;
    }
}

// Resamples the tile's pool for this surface (weighted reservoir sampling) and shades the winner with one
// shadow ray. The resampling target is the emitted luminance times the geometry term - the emitter's own map is
// not read here, which costs nothing: the ratio of the shaded sample to its target puts the map back.
float3 ResampleEmissiveDirect(float3 surfacePos, float3 N, float3 V, PBRAttributes pbr, float specProb,
                              LightingInputs inputs, inout RNG rng)
{
    const float selectionTotal = g_PathTracer.m_EmissiveTriangleSelectionTotal;
    if (selectionTotal <= 0.0f)
        return float3(0.0f, 0.0f, 0.0f);

    float weightSum   = 0.0f;
    float chosenTarget = 0.0f;
    float chosenPdf   = 0.0f;
    EmissiveCandidate chosen = (EmissiveCandidate)0;

    for (uint i = 0; i < kPoolSize; ++i)
    {
        const EmissiveCandidate candidate = g_CandidatePool[i];
        if (candidate.m_Luminance <= 0.0f)
            continue;

        float3 toLight;
        float dist;
        float cosLight;
        const float lightPdf = EmissiveLightPdf(candidate, surfacePos, toLight, dist, cosLight);
        if (lightPdf <= 0.0f)
            continue;

        const float cosSurface = dot(N, toLight);
        if (cosSurface <= 0.0f)
            continue;

        // Solid-angle integrand proxy: the emitter's luminance and the surface's cosine, with the BRDF left out
        // (it is a per-candidate factor that the shaded value below puts back). The geometry term is not here -
        // it is already inside the light density this weight divides by.
        const float target = candidate.m_Luminance * cosSurface;
        const float weight = target / lightPdf;
        weightSum += weight;
        if (NextFloat(rng) * weightSum < weight)
        {
            chosen       = candidate;
            chosenTarget = target;
            chosenPdf    = lightPdf;
        }
    }

    if (weightSum <= 0.0f || chosenTarget <= 0.0f)
        return float3(0.0f, 0.0f, 0.0f);

    float3 toLight;
    float dist;
    float cosLight;
    // Re-evaluated rather than kept: the reservoir only has to hold what identifies the sample.
    const float lightPdf = EmissiveLightPdf(chosen, surfacePos, toLight, dist, cosLight);
    const srrhi::MaterialConstants mat = g_Materials[g_Instances[chosen.m_Instance].m_MaterialIndex];
    const float3 emitted = EvalEmissive(mat, chosen.m_Uv);
    if (all(emitted <= 0.0f) || lightPdf <= 0.0f)
        return float3(0.0f, 0.0f, 0.0f);

    inputs.L = toLight;
    PrepareLightingByproducts(inputs);
    const float shadow = CalculateRTShadow<true>(inputs, toLight, dist);
    const LightingComponents comp = EvaluateDirectLight(inputs, emitted, shadow);

    // Balance heuristic against the BSDF that could have found the same emitter on its own. The emission a BSDF
    // ray lands on is weighted against this same density, so the two strategies split the light instead of both
    // counting it.
    const float mis = MisBalance(chosenPdf, BsdfPdf(N, V, toLight, pbr.roughness, specProb));

    // The resampling estimate: the pool's mean weight (the estimate of the target's integral) times this
    // sample's true-to-target ratio, so the proxy target drops out and only the shaded contribution remains.
    return (comp.diffuse + comp.specular) * (weightSum / float(kPoolSize)) / chosenTarget * mis;
}

// ─── Compute Shader Entry Point ───────────────────────────────────────────────
[numthreads(16, 16, 1)]
void PathTracer_CSMain(uint3 dispatchThreadID : SV_DispatchThreadID,
                       uint2 groupThreadID : SV_GroupThreadID)
{
    // The pool is filled before anything can return: the barrier below needs every thread of the tile, and a
    // candidate does not depend on the pixel it was drawn from - only the resampling does. A thread outside the
    // viewport (a partial tile at the edge) still draws, and then leaves.
    RNG rng = InitRNG(dispatchThreadID.xy, g_PathTracer.m_AccumulationIndex);
    DrawCandidatePoolSlots(groupThreadID.y * kPoolTileSize + groupThreadID.x, rng);
    GroupMemoryBarrierWithGroupSync();

    if (dispatchThreadID.x >= (uint)g_PathTracer.m_View.m_ViewportSize.x ||
        dispatchThreadID.y >= (uint)g_PathTracer.m_View.m_ViewportSize.y)
        return;

    // ── Primary ray setup ───────────────────────────────────────────────────
    float2 jitter  = g_PathTracer.m_Jitter;
    float2 uv      = (float2(dispatchThreadID.xy) + 0.5f + jitter) * g_PathTracer.m_View.m_ViewportSizeInv;
    float2 clipPos = UVToClipXY(uv);

    float4 rayEndFar = MatrixMultiply(float4(clipPos, 0.9f, 1.0f), g_PathTracer.m_View.m_MatClipToWorldNoOffset);
    rayEndFar.xyz   /= rayEndFar.w;

    RayDesc ray;
    ray.Origin    = g_PathTracer.m_CameraPos.xyz;
    ray.Direction = normalize(rayEndFar.xyz - ray.Origin);
    ray.TMin      = 0.0f;
    ray.TMax      = 1e10f;

    // ── Path state ──────────────────────────────────────────────────────────

    float3 throughput = float3(1.0f, 1.0f, 1.0f);
    float3 accumulatedRadiance = float3(0.0f, 0.0f, 0.0f);
    bool inDielectricVolume = false;
    float interiorIOR = 1.0f;
    float3 interiorSigmaA = float3(0.0f, 0.0f, 0.0f);
    float3 interiorSigmaS = float3(0.0f, 0.0f, 0.0f);

    // Whether the ray that arrived at the current hit was sampled from a mirror-like lobe, and the density
    // the BSDF strategy assigned to it.
    bool  bEmissionUnweighted = true;
    float pdfIncoming         = 0.0f;
    int maxBounces = (int)g_PathTracer.m_MaxBounces;

    for (int bounce = 0; bounce < maxBounces; ++bounce)
    {
        RayHitInfo hit;
        bool didHit = TraceRayStandard(ray, rng, hit, g_SceneAS, g_Instances, g_MeshData, g_Materials, g_Indices, g_Vertices);

        if (didHit)
        {
            srrhi::PerInstanceData inst  = g_Instances[hit.m_InstanceIndex];
            srrhi::MeshData mesh         = g_MeshData[inst.m_MeshDataIndex];
            srrhi::MaterialConstants mat = g_Materials[inst.m_MaterialIndex];

            // Apply Beer-Lambert attenuation only while the current segment is in a medium.
            if (inDielectricVolume)
            {
                throughput *= EvalTransmittance(interiorSigmaA, interiorSigmaS, hit.m_RayT);
            }

            // LOD 0, and the acceleration structures this mode traces are the LOD 0 ones: the cluster LOD patch
            // that would point an instance at a reduced level is not run for the reference path tracer (see
            // TLASRenderer::Setup), so the primitive index of a hit is always LOD 0's.
            inst.m_LODIndex = 0;
            FullHitAttributes attr = GetFullHitAttributes(hit, ray, inst, mesh, g_Indices, g_Vertices);
            PBRAttributes     pbr  = GetPBRAttributes(attr, mat, 0.0f);

            // ── Emissive radiance ───────────────────────────────────────────────────────
            // Taken before the scattering decision: a surface that also transmits (lamp shades) still emits,
            // and the transmission branch leaves this hit with `continue`. A ray that came off a mirror-like
            // lobe is the only strategy that can reach an emitter through it, so its emission is taken whole;
            // every other lobe is also sampled as a light below and the two are combined by MIS, which is what
            // stops a lamp found by a lucky bounce from arriving as a firefly.
            float3 emitted = throughput * pbr.emissive;
            if (any(emitted > 0.0f))
            {
                float weight = 1.0f;
                if (!bEmissionUnweighted)
                {
                    float lightPdf;
                    if (EmissiveHitPdf(hit.m_PrimitiveIndex, mesh, mat.m_EmissiveFactor.xyz, ray.Direction,
                                       hit.m_RayT, inst.m_World, lightPdf) && lightPdf > 0.0f)
                    {
                        weight = MisBalance(pdfIncoming, lightPdf);
                    }
                }
                accumulatedRadiance += bounce > 0 ? ClampIndirectRadiance(emitted * weight, kIndirectRadianceCap)
                                                  : emitted * weight;
            }

            // ── Next Event Estimation (direct lighting) ────────────────────
            float3 p_atmo = GetAtmospherePos(attr.m_WorldPos);

            float3 Ng = normalize(attr.m_WorldNormal);
            float3 N = pbr.normal;
            float3 V = -ray.Direction;
            bool isFrontFace = dot(Ng, ray.Direction) < 0.0f;

            // Flip normal for back-face hits so lighting is consistent
            if (dot(N, V) < 0.0f)
                N = -N;

            LightingInputs inputs;
            inputs.N                = N;
            inputs.V                = V;
            inputs.L                = float3(0, 0, 0); // will be set per-light in the loop
            inputs.worldPos         = attr.m_WorldPos;
            inputs.baseColor        = pbr.baseColor;
            inputs.roughness        = pbr.roughness;
            inputs.metallic         = pbr.metallic;
            inputs.ior              = mat.m_IOR;
            inputs.enableRTShadows  = true;
            inputs.sceneAS          = g_SceneAS;
            inputs.instances        = g_Instances;
            inputs.meshData         = g_MeshData;
            inputs.materials        = g_Materials;
            inputs.indices          = g_Indices;
            inputs.vertices         = g_Vertices;
            inputs.lights           = g_Lights;
            inputs.sunRadiance      = GetAtmosphereSunRadiance(p_atmo, g_PathTracer.m_SunDirection, g_Lights[0].m_Intensity);
            inputs.sunDirection     = g_PathTracer.m_SunDirection;
            inputs.useSunRadiance   = true;
            inputs.sunShadow        = 0.0f; // unused in PATH_TRACER_MODE — each sample casts its own shadow ray

            PrepareLightingByproducts(inputs);

            // Specular selection probability: higher for metals / high Fresnel. Taken once per hit, from the
            // Fresnel with no light direction set (a property of the lobe rather than of one light), because
            // the BSDF density used for MIS and the sample drawn from it have to agree on it.
            const float specProb = clamp(lerp(inputs.F.r * 0.5f + 0.5f * pbr.metallic, 1.0f, pbr.metallic), 0.1f, 0.9f);

            // ── BSDF-Driven Transmission ──────────────────────────────────
            // Handles both thin-walled surfaces (no refraction bend, eta_refract = 1)
            // and thick/volumetric surfaces (full IOR refraction).
            // Uses exact dielectric Fresnel for lobe selection and GGX microfacets
            // for rough transmission with proper refraction PDF Jacobian.
            if (mat.m_TransmissionFactor > 0.0f || mat.m_AlphaMode == srrhi::CommonConsts::ALPHA_MODE_BLEND)
            {
                float effectiveAlpha     = (mat.m_AlphaMode == srrhi::CommonConsts::ALPHA_MODE_BLEND) ? pbr.alpha : 1.0f;
                float transmissionFactor = max(mat.m_TransmissionFactor, 1.0f - effectiveAlpha);

                float materialIOR = max(mat.m_IOR, 1.0001f);
                float outsideIOR  = inDielectricVolume ? interiorIOR : 1.0f;
                float etaSurface  = isFrontFace ? (outsideIOR / materialIOR) : (materialIOR / outsideIOR);

                // etaFresnel uses the actual interface ratio; etaRefract is forced to 1 for thin surfaces.
                float etaFresnel = etaSurface;
                float etaRefract = (mat.m_IsThinSurface != 0) ? 1.0f : etaFresnel;

                // Dielectric Fresnel at the geometry normal for lobe-selection probability
                float cosThetaT_geo;
                float F = EvalFresnelDielectric(etaFresnel, max(dot(N, V), 0.0f), cosThetaT_geo);

                // Transmission probability: (1 - Fresnel) * transmissionFactor
                float probT = saturate((1.0f - F) * transmissionFactor);

                if (NextFloat(rng) < probT)
                {
                    // ── Transmission path ─────────────────────────────────
                    float3 refractedDir;
                    float3 bsdfWeight;

                    if (pbr.roughness <= 0.08f)
                    {
                        // ── Delta (specular) transmission ─────────────────
                        // Refract with etaRefract: thin→pass-through, thick→bend
                        refractedDir = refract(ray.Direction, N, etaRefract);
                        if (dot(refractedDir, refractedDir) < 1e-8f)
                            refractedDir = reflect(ray.Direction, N); // TIR fallback

                        // Delta lobe weight: baseColor * (1-F) / probT cancels to just baseColor
                        // since probT = (1-F) * transmissionFactor already accounts for selection probability
                        bsdfWeight = pbr.baseColor.rgb;
                    }
                    else
                    {
                        // ── Specular (GGX rough) transmission ─────────────
                        float3 H    = SampleGGX_VNDF(NextFloat2(rng), N, V, pbr.roughness);
                        float VdotH = saturate(dot(V, H));

                        // Microfacet Fresnel (Fresnel uses real IOR, refract uses etaRefract)
                        float cosThetaT_mf;
                        float F_mf = EvalFresnelDielectric(etaFresnel, VdotH, cosThetaT_mf);

                        // Refract through half-vector H.
                        // Formula (RTXPT convention, wi = V view, wo = transmitted):
                        //   wo = (etaRefract * VdotH - cosThetaT_mf) * H - etaRefract * V
                        // For etaRefract = 1 (thin) this reduces to -V = ray.Direction, preserving pass-through.
                        float cosThetaT_for_dir;
                        EvalFresnelDielectric(etaRefract, VdotH, cosThetaT_for_dir);
                        refractedDir = (etaRefract * VdotH - cosThetaT_for_dir) * H - etaRefract * V;
                        if (dot(refractedDir, refractedDir) < 1e-8f)
                            refractedDir = reflect(ray.Direction, H); // TIR fallback
                        refractedDir = normalize(refractedDir);

                        // GGX transmission weight = (1 - F_mf) * G1(L_t) * NdotL_t / probT
                        // Derivation: BSDF_T * NdotL_t / (probT * pdf_VNDF * J_refraction)
                        // where J_refraction is the refraction Jacobian dΩ_h / dΩ_t:
                        //   J = eta_refract^2 * |LdotH| / (|LdotH| + etaRefract * VdotH)^2
                        // The refraction PDF Jacobian correction (from RTXPT BxDF::evalPdf):
                        //   pdf_T = pdf_VNDF(H) * VdotH * 4 * |LdotH| / (|LdotH| + eta * VdotH)^2
                        // Combining BSDF/pdf gives the simplified form below.
                        float alpha  = pbr.roughness * pbr.roughness;
                        float alpha2 = alpha * alpha;
                        float NdotL_t = abs(dot(N, refractedDir));
                        float G1_t = (NdotL_t > srrhi::CommonConsts::kEpsilon)
                            ? 2.0f * NdotL_t / (NdotL_t + sqrt(alpha2 + (1.0f - alpha2) * NdotL_t * NdotL_t))
                            : 0.0f;

                        // GGX transmission weight accounts for microfacet normal distribution
                        // after stochastic lobe selection (probT already factored in)
                        bsdfWeight = pbr.baseColor.rgb * (1.0f - F_mf) * G1_t * NdotL_t;
                    }

                    throughput *= bsdfWeight;

                    if (mat.m_IsThinSurface == 0)
                    {
                        if (isFrontFace)
                        {
                            inDielectricVolume = true;
                            interiorIOR = materialIOR;
                            interiorSigmaA = mat.m_SigmaA;
                            interiorSigmaS = mat.m_SigmaS;
                        }
                        else
                        {
                            inDielectricVolume = false;
                            interiorIOR = 1.0f;
                            interiorSigmaA = float3(0.0f, 0.0f, 0.0f);
                            interiorSigmaS = float3(0.0f, 0.0f, 0.0f);
                        }
                    }

                    // Advance ray: push the origin past the surface (opposite to geometry normal)
                    ray.Origin    = attr.m_WorldPos - N * 0.001f;
                    ray.Direction = normalize(refractedDir);
                    ray.TMin      = 1e-4f;
                    ray.TMax      = 1e10f;
                    // The direct-light estimate below has no transmission lobe, so light that arrives
                    // through the surface is only ever found by this ray: its emission is taken whole.
                    bEmissionUnweighted = true;
                    continue;
                }
                // Reflection fallback: fall through to direct lighting + BRDF sampling
            }

            LightingComponents direct = AccumulateDirectLighting(inputs, g_PathTracer.m_LightCount, g_PathTracer.m_CosSunAngularRadius, rng);
            accumulatedRadiance += throughput * (direct.diffuse + (bounce == 0 ? direct.specular : 0.0f));

            // ── Emissive geometry as a light ─────────────────────────────────────────────
            // The lamps of a scene are emissive triangles, which the analytic list above does not hold, so
            // without this the only way a path finds one is a random bounce landing on it. Every hit resamples
            // over the tile's whole candidate pool - one shadow ray for 128 candidates, see
            // ResampleEmissiveDirect. That matters most at the secondary vertices: the light a surface receives
            // after one or more bounces is what the image is noisiest in, and one draw out of 76 248 triangles
            // there is a very poor look at the scene's emitters.
            accumulatedRadiance += throughput *
                ResampleEmissiveDirect(attr.m_WorldPos, N, V, pbr, specProb, inputs, rng);

            // ── Russian Roulette termination (start after bounce 2) ────────
            if (bounce >= 2)
            {
                float continuePr = saturate(max(throughput.r, max(throughput.g, throughput.b)));
                if (NextFloat(rng) > continuePr)
                    break;
                throughput /= continuePr;
            }

            // ── BRDF Importance Sampling ───────────────────────────────────

            float3 newDir;
            float3 brdfWeight;

            if (NextFloat(rng) < specProb)
            {
                // ---- Specular: GGX VNDF sample ----
                float3 H = SampleGGX_VNDF(NextFloat2(rng), N, V, pbr.roughness);
                newDir = reflect(-V, H);

                if (dot(N, newDir) <= 0.0f)
                    break;

                brdfWeight = EvalGGX_VNDF_Weight(inputs.F0, N, V, newDir, H, pbr.roughness) / specProb;
                bEmissionUnweighted = false;
            }
            else
            {
                // ---- Diffuse: cosine-weighted hemisphere sample ----
                newDir = SampleHemisphereCosine(NextFloat2(rng), N);

                if (dot(N, newDir) <= 0.0f)
                    break;

                // weight = albedo * (1-metallic)  (PDF = NdotL/srrhi::CommonConsts::PI, BRDF = albedo/srrhi::CommonConsts::PI, NdotL cancels)
                brdfWeight = pbr.baseColor * (1.0f - pbr.metallic) / (1.0f - specProb);
                bEmissionUnweighted = false;
            }

            // Density the BSDF strategy gave this direction, for the MIS weight the next hit gives the
            // emission it finds.
            pdfIncoming = BsdfPdf(N, V, newDir, pbr.roughness, specProb);

            throughput *= brdfWeight;

            // Bail out if path contribution is negligible
            if (max(throughput.r, max(throughput.g, throughput.b)) < 0.01f)
                break;

            // ── Advance ray ────────────────────────────────────────────────
            ray.Origin    = attr.m_WorldPos;
            ray.Direction = newDir;
            ray.TMin      = 1e-4f;
            ray.TMax      = 1e10f;
        }
        else
        {
            // ── Miss: accumulate sky and end path ──────────────────────────
            bool bAddSunDisk = (bounce == 0); // only add sun disk for primary rays to avoid brightening from multiple bounces
            float3 skyRadiance = GetAtmosphereSkyRadiance(
                ray.Origin,
                ray.Direction,
                g_PathTracer.m_SunDirection,
                g_Lights[0].m_Intensity,
                bAddSunDisk);

            accumulatedRadiance += throughput * skyRadiance;
            break;
        }
    }

    // ── Accumulation ────────────────────────────────────────────────────────
    float4 accum = float4(accumulatedRadiance, 1.0f);
    if (g_PathTracer.m_AccumulationIndex > 0)
    {
        accum += g_Accumulation[dispatchThreadID.xy];
    }
    g_Accumulation[dispatchThreadID.xy] = accum;

    g_Output[dispatchThreadID.xy] = float4(accum.rgb / accum.a, 1.0f);
}
