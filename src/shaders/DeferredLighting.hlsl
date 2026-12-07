#define DEFERRED_PASS
#include "Common.hlsli"
#include "Bindless.hlsli"
#include "CommonLighting.hlsli"
#include "Atmosphere.hlsli"

#include "srrhi/hlsl/GPULight.hlsli"
#include "srrhi/hlsl/DeferredLighting.hlsli"

#ifdef WITH_NRD
#include <NRD.hlsli>
#endif

static const srrhi::DeferredLightingConstants g_Deferred = srrhi::DeferredLightingInputs::GetDeferredCB();

static const Texture2D<float4>                          g_GBufferAlbedo      = srrhi::DeferredLightingInputs::GetGBufferAlbedo();
static const Texture2D<float2>                          g_GBufferNormals     = srrhi::DeferredLightingInputs::GetGBufferNormals();
static const Texture2D<float2>                          g_GBufferORM         = srrhi::DeferredLightingInputs::GetGBufferORM();
static const Texture2D<float4>                          g_GBufferEmissive    = srrhi::DeferredLightingInputs::GetGBufferEmissive();
static const Texture2D<float2>                          g_GBufferMotion      = srrhi::DeferredLightingInputs::GetGBufferMotion();
static const Texture2D<float>                           g_Depth              = srrhi::DeferredLightingInputs::GetDepth();
static const RaytracingAccelerationStructure            g_SceneAS            = srrhi::DeferredLightingInputs::GetSceneAS();
static const StructuredBuffer<srrhi::PerInstanceData>   g_Instances          = srrhi::DeferredLightingInputs::GetInstances();
static const StructuredBuffer<srrhi::MaterialConstants> g_Materials          = srrhi::DeferredLightingInputs::GetMaterials();
static const StructuredBuffer<srrhi::VertexQuantized>   g_Vertices           = srrhi::DeferredLightingInputs::GetVertices();
static const StructuredBuffer<srrhi::MeshData>          g_MeshData           = srrhi::DeferredLightingInputs::GetMeshData();
static const StructuredBuffer<uint>                     g_Indices            = srrhi::DeferredLightingInputs::GetIndices();
static const StructuredBuffer<srrhi::GPULight>          g_Lights             = srrhi::DeferredLightingInputs::GetLights();
static const Texture2D<float4>                          g_RTXDIDIComposited  = srrhi::DeferredLightingInputs::GetRTXDIDIComposited();
static const Texture2D<float4>                          g_SHARCIndirect      = srrhi::DeferredLightingInputs::GetSHARCIndirect();
static const Texture2D<float>                           g_RTAO               = srrhi::DeferredLightingInputs::GetRTAODenoisedAO();
static const Texture2D<float4>                          g_RTAODebug          = srrhi::DeferredLightingInputs::GetRTAODebug();

float4 DeferredLighting_PSMain(FullScreenVertexOut input) : SV_Target
{
    uint2 uvInt = uint2(input.pos.xy);
    float2 uv = input.uv;
    
    float depth = g_Depth.Load(uint3(uvInt, 0));
    
    // Position/Ray reconstruction
    float4 clipPos;
    clipPos.x = uv.x * 2.0f - 1.0f;
    clipPos.y = (1.0f - uv.y) * 2.0f - 1.0f;
    clipPos.z = depth;
    clipPos.w = 1.0f;

    float4 worldPosFour = MatrixMultiply(clipPos, g_Deferred.m_View.m_MatClipToWorld);
    float3 worldPos = worldPosFour.xyz / worldPosFour.w;
    float3 V = normalize(g_Deferred.m_CameraPos.xyz - worldPos);

    float4 albedoAlpha = g_GBufferAlbedo.Load(uint3(uvInt, 0));
    float3 baseColor = albedoAlpha.rgb;
    float alpha = albedoAlpha.a;

    float3 N = DecodeNormal(g_GBufferNormals.Load(uint3(uvInt, 0)));
    float2 orm = g_GBufferORM.Load(uint3(uvInt, 0));
    float roughness = orm.r;
    float metallic = orm.g;

    float3 emissive = g_GBufferEmissive.Load(uint3(uvInt, 0)).rgb;

    // A debug view shows one property of the surface itself, so resolve it before any lighting work: the
    // frame does not pay for sun shadows, ReSTIR or SHARC that the view never displays. The ReGIR cell view
    // is the exception -- RTXDI draws it into its composited output, so it goes through the path below.
    if (g_Deferred.m_DebugMode != srrhi::CommonConsts::DEBUG_MODE_NONE &&
        g_Deferred.m_DebugMode != srrhi::CommonConsts::DEBUG_MODE_REGIR_CELLS)
    {
        if (g_Deferred.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_WORLD_NORMALS)
            return float4(N * 0.5f + 0.5f, alpha);
        if (g_Deferred.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_ALBEDO)
            return float4(baseColor, alpha);
        if (g_Deferred.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_ROUGHNESS)
            return float4(roughness.xxx, alpha);
        if (g_Deferred.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_METALLIC)
            return float4(metallic.xxx, alpha);
        if (g_Deferred.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_EMISSIVE)
            return float4(emissive, alpha);
        if (g_Deferred.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_MOTION_VECTORS)
            return float4(abs(g_GBufferMotion.Load(uint3(uvInt, 0)).xy), 0.0f, alpha);

        if (g_Deferred.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_STREAMING_MIP)
            return float4(emissive, alpha); // the base pass writes this view into the emissive target

        if (g_Deferred.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_RTAO)
            return float4(g_RTAODebug.Load(uint3(uvInt, 0)).rgb, 1.0f);

        // Every remaining view (instances, clusters, cluster LOD/triangles, LOD) writes its colour
        // into the albedo target; passing it through unlit is what makes it readable, and lighting it would
        // mix in the noise the view exists to see past.
        return float4(baseColor, alpha);
    }

    LightingInputs lightingInputs;
    lightingInputs.N = N;
    lightingInputs.V = V;
    lightingInputs.L = float3(0, 1, 0); // Placeholder, updated in loop
    lightingInputs.baseColor = baseColor;
    lightingInputs.roughness = roughness;
    lightingInputs.metallic = metallic;
    lightingInputs.ior = 1.5f; // Default IOR for opaque
    lightingInputs.worldPos = worldPos;
    lightingInputs.enableRTShadows = g_Deferred.m_EnableRTShadows != 0;
    lightingInputs.sceneAS = g_SceneAS;
    lightingInputs.instances = g_Instances;
    lightingInputs.meshData = g_MeshData;
    lightingInputs.materials = g_Materials;
    lightingInputs.indices = g_Indices;
    lightingInputs.vertices = g_Vertices;
    lightingInputs.lights = g_Lights;
    lightingInputs.sunRadiance = 0;
    lightingInputs.sunDirection = g_Deferred.m_SunDirection;
    lightingInputs.useSunRadiance = false;
    lightingInputs.sunShadow = 1.0f;

    float3 color = 0;
    if (g_Deferred.m_UseReSTIRDI != 0)
    {
        // CompositingPass already remodulated DI by albedo and added emissive.
        color = g_RTXDIDIComposited.Load(uint3(uvInt, 0)).rgb;
    }
    else
    {
        float3 p_atmo = GetAtmospherePos(worldPos);

        if (g_Deferred.m_EnableSky)
        {
            // Use solar_irradiance * transmittance as the direct sun radiance at surface
            lightingInputs.sunRadiance = GetAtmosphereSunRadiance(p_atmo, g_Deferred.m_SunDirection, g_Lights[0].m_Intensity);
            lightingInputs.sunShadow = CalculateRTShadow(lightingInputs, lightingInputs.sunDirection, 1e10f);
            lightingInputs.useSunRadiance = true;
        }

        LightingComponents directLighting = AccumulateDirectLighting(lightingInputs, g_Deferred.m_LightCount);
        color = directLighting.diffuse + directLighting.specular;
        color += emissive;
    }

    // ---- SHARC Indirect ----
    // The cache query writes NRD-packed DEMODULATED radiance (YCoCg + normalised hit distance) so the
    // full-resolution image can be denoised; undo both packings, apply this surface's BSDF, then the
    // ambient occlusion. Filtering the indirect before this pass is what keeps it quiet; multiplying the
    // AO here, per pixel, is what keeps the occlusion detail.
    if (g_Deferred.m_IndirectLightingMode == srrhi::IndirectLightingMode::INDIRECT_LIGHTING_MODE_SHARC ||
        g_Deferred.m_IndirectLightingMode == srrhi::IndirectLightingMode::INDIRECT_LIGHTING_MODE_RESTIR_GI_SHARC)
    {
        // Ambient occlusion attenuates indirect light only. It is applied here, to the final
        // full-resolution indirect result, not inside the indirect estimator: the cache/ReSTIR radiance
        // is low frequency, so multiplying it per pixel here is what keeps the AO detail.
        const float ao = (g_Deferred.m_UseRTAO != 0)
            ? SampleAmbientOcclusion(g_RTAO, uvInt, g_Deferred.m_View.m_ViewportSize, g_Deferred.m_AOStrength)
            : 1.0f;

        const float4 packed = g_SHARCIndirect.Load(uint3(uvInt, 0));
#ifdef WITH_NRD
        const float3 indirectRadiance = REBLUR_BackEnd_UnpackRadianceAndNormHitDist(packed).rgb;
#else
        const float3 indirectRadiance = packed.rgb;
#endif
        // The cached radiance already carries the hit surface's BSDF but not this one's, so the primary
        // throughput goes on here — after the denoiser, so albedo edges are not averaged across.
        color += indirectRadiance * (baseColor * (1.0f - metallic)) * ao;
    }

    return float4(color, alpha);
}
