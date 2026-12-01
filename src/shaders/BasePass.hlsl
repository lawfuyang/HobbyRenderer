#include "Culling.hlsli"
#include "Bindless.hlsli"
#include "CommonLighting.hlsli"
#include "Atmosphere.hlsli"
#include "BasePassCommon.hlsli"
#include "GBufferMaterial.hlsli"
#include "StreamingMipLUT.hlsli"

#include "srrhi/hlsl/BasePass.hlsli"

static const StructuredBuffer<srrhi::MeshData>          g_MeshData         = srrhi::BasePassInputs::GetMeshData();
static const Texture2D<float>                           g_HZB              = srrhi::BasePassInputs::GetHZB();
static const RaytracingAccelerationStructure            g_SceneAS          = srrhi::BasePassInputs::GetSceneAS();
static const StructuredBuffer<uint>                     g_Indices          = srrhi::BasePassInputs::GetIndices();
static const Texture2D<float4>                          g_OpaqueColor      = srrhi::BasePassInputs::GetOpaqueColor();
static const StructuredBuffer<srrhi::GPULight>          g_Lights           = srrhi::BasePassInputs::GetLights();




VSOut VSMain(uint vertexID : SV_VertexID, uint instanceID : SV_StartInstanceLocation)
{
    srrhi::PerInstanceData inst = g_Instances[instanceID];
    srrhi::Vertex v = UnpackVertex(g_Vertices[vertexID]);
    return PrepareVSOut(v, inst, instanceID, 0);
}

// Direction of refracted light.
float3 GetVolumeTransmissionRay(float3 n, float3 v, float thickness, float ior, float3 modelScale)
{
    float3 refractionVector = refract(-v, normalize(n), 1.0 / ior);
    return normalize(refractionVector) * thickness * modelScale;
}

// Compute attenuated light as it travels through a volume.
float3 ApplyVolumeAttenuation(float3 radiance, float transmissionDistance, float3 attenuationColor, float attenuationDistance)
{
    if (attenuationDistance <= 0.0)
    {
        // Attenuation distance is +∞ (which we indicate by zero), i.e. the transmitted color is not attenuated at all.
        return radiance;
    }
    else
    {
        // Compute light attenuation using Beer's law.
        float3 transmittance = pow(max(attenuationColor, 0.0001), float3(transmissionDistance / attenuationDistance, transmissionDistance / attenuationDistance, transmissionDistance / attenuationDistance));
        return transmittance * radiance;
    }
}

#if defined(FORWARD_TRANSPARENT)
// The transparent bucket is the only forward-shaded path left, so it keeps its own body: it needs the material
// samples and then lights them itself, where the G-buffer buckets hand the same samples to the shared evaluation.
float4 ShadeForward(VSOut input)
{
    // Instance + material
    srrhi::PerInstanceData inst = g_Instances[input.instanceID];
    srrhi::MaterialConstants mat = g_Materials[inst.m_MaterialIndex];

    // Texture sampling (only when present)
    bool hasAlbedo = (mat.m_TextureFlags & srrhi::CommonConsts::TEXFLAG_ALBEDO) != 0;
    float4 albedoSample = hasAlbedo
        ? SampleBindlessStreamedTexture(mat.m_AlbedoTextureIndex, mat.m_AlbedoSamplerIndex,
                                        mat.m_AlbedoMinMipIndex, mat.m_AlbedoFeedbackIndex, input.uv,
                                        g_PerFrame.m_ForcedTextureMip, uint2(mat.m_MinMipDimsX, mat.m_MinMipDimsY))
        : float4(mat.m_BaseColor.xyz, mat.m_BaseColor.w);

    // Alpha test (discard) as early as possible
    float alpha = hasAlbedo ? (albedoSample.w * mat.m_BaseColor.w) : mat.m_BaseColor.w;
    
#if defined(ALPHA_TEST)
    if (alpha < mat.m_AlphaCutoff)
    {
        discard;
    }
#endif

    bool hasORM = (mat.m_TextureFlags & srrhi::CommonConsts::TEXFLAG_ROUGHNESS_METALLIC) != 0;
    float4 ormSample = hasORM
        ? SampleBindlessStreamedTexture(mat.m_RoughnessMetallicTextureIndex, mat.m_RoughnessSamplerIndex,
                                        mat.m_RoughnessMinMipIndex, mat.m_RoughnessFeedbackIndex, input.uv,
                                        g_PerFrame.m_ForcedTextureMip, uint2(mat.m_MinMipDimsX, mat.m_MinMipDimsY))
        : float4(mat.m_RoughnessMetallic.x, mat.m_RoughnessMetallic.y, 1.0f, 0.0f); // R=occ, G=rough, B=metal

    bool hasNormal = (mat.m_TextureFlags & srrhi::CommonConsts::TEXFLAG_NORMAL) != 0;
    float4 nmSample = hasNormal
        ? SampleBindlessStreamedTexture(mat.m_NormalTextureIndex, mat.m_NormalSamplerIndex,
                                        mat.m_NormalMinMipIndex, mat.m_NormalFeedbackIndex, input.uv,
                                        g_PerFrame.m_ForcedTextureMip, uint2(mat.m_MinMipDimsX, mat.m_MinMipDimsY))
        : float4(0.5f, 0.5f, 1.0f, 0.0f);

    bool hasEmissive = (mat.m_TextureFlags & srrhi::CommonConsts::TEXFLAG_EMISSIVE) != 0;
    float4 emissiveSample = hasEmissive
        ? SampleBindlessStreamedTexture(mat.m_EmissiveTextureIndex, mat.m_EmissiveSamplerIndex,
                                        mat.m_EmissiveMinMipIndex, mat.m_EmissiveFeedbackIndex, input.uv,
                                        g_PerFrame.m_ForcedTextureMip, uint2(mat.m_MinMipDimsX, mat.m_MinMipDimsY))
        : float4(1.0f, 1.0f, 1.0f, 1.0f);

    // Normal (from normal map when available)
    float3 N;
    if (hasNormal)
    {
        N = TransformNormalWithTBN(nmSample.xy, input.normal, input.tangent.xyz, input.tangent.w);
    }
    else
    {
        N = normalize(input.normal);
    }

    // Base color
    float3 baseColor = hasAlbedo ? (albedoSample.xyz * mat.m_BaseColor.xyz) : mat.m_BaseColor.xyz;

    // Material properties (roughness, metallic)
    float roughness = mat.m_RoughnessMetallic.x;
    float metallic = mat.m_RoughnessMetallic.y;
    if (hasORM)
    {
        // ORM texture layout: G = roughness, B = metallic
        roughness = ormSample.g;
        metallic = ormSample.b;
    }

    // Prevent perfectly smooth surfaces to avoid artifacts
    roughness = max(roughness, 0.04f);

    // Emissive
    float3 emissive = mat.m_EmissiveFactor.xyz;
    if (hasEmissive)
    {
        emissive *= emissiveSample.xyz;
    }

    float3 V = normalize(g_PerFrame.m_CameraPos.xyz - input.worldPos);
    
    if (dot(N, V) < 0.0f)
    {
        N = -N; // Shading normals must always face the viewer
    }

    LightingInputs lightingInputs;
    lightingInputs.N = N;
    lightingInputs.V = V;
    lightingInputs.L = float3(0, 1, 0); // Placeholder
    lightingInputs.baseColor = baseColor;
    lightingInputs.roughness = roughness;
    lightingInputs.metallic = metallic;
    lightingInputs.ior = mat.m_IOR;
    lightingInputs.worldPos = input.worldPos;
    lightingInputs.enableRTShadows = g_PerFrame.m_EnableRTShadows != 0;
    lightingInputs.sceneAS = g_SceneAS;
    lightingInputs.instances = g_Instances;
    lightingInputs.meshData = g_MeshData;
    lightingInputs.materials = g_Materials;
    lightingInputs.indices = g_Indices;
    lightingInputs.vertices = g_Vertices;
    lightingInputs.lights = g_Lights;
    lightingInputs.sunRadiance = 0;
    lightingInputs.sunDirection = g_PerFrame.m_SunDirection;
    lightingInputs.useSunRadiance = false;
    lightingInputs.sunShadow = 1.0f;

    float3 color = 0;
    float3 directSpecular = 0;

    float3 p_atmo = GetAtmospherePos(input.worldPos);

    if (g_PerFrame.m_EnableSky)
    {
        // Use solar_irradiance * transmittance as the direct sun radiance at surface
        lightingInputs.sunRadiance = GetAtmosphereSunRadiance(p_atmo, g_PerFrame.m_SunDirection, g_Lights[0].m_Intensity);
        lightingInputs.sunShadow = CalculateRTShadow(lightingInputs, lightingInputs.sunDirection, 1e10f);
        lightingInputs.useSunRadiance = true;
    }

    LightingComponents directLighting = AccumulateDirectLighting(lightingInputs, g_PerFrame.m_LightCount);
    float3 directDiffuse = directLighting.diffuse;
    directSpecular = directLighting.specular;

    PrepareLightingByproducts(lightingInputs);

    color = directDiffuse + directSpecular;

    // Refraction logic
    if (mat.m_TransmissionFactor > 0.0)
    {
        // Get model scale for world-space thickness
        float3 modelScale = float3(
            length(inst.m_World[0].xyz),
            length(inst.m_World[1].xyz),
            length(inst.m_World[2].xyz)
        );

        // --- Refraction ray tracing ---
        float3 transmissionRay = GetVolumeTransmissionRay(N, V, mat.m_ThicknessFactor, mat.m_IOR, modelScale);
        float3 refractedRayExit = input.worldPos + transmissionRay;

        // Project to screen space
        float4 refractClipPos = MatrixMultiply(float4(refractedRayExit, 1.0), g_PerFrame.m_View.m_MatWorldToClip);
        float2 refractUV = (refractClipPos.xy / refractClipPos.w) * float2(0.5, -0.5) + 0.5;

        // Sample background with roughness-based LOD
        // Formula: Scale roughness by the maximum LOD to get fine details at low roughness
        float maxLod = float(g_PerFrame.m_OpaqueColorMipCount - 1);
        float lod = roughness * maxLod;
        lod = min(lod, 6); // TODO: garbage mips beyond mip 6? need to debug SPD
        
        SamplerState clampSam = SamplerDescriptorHeap[NonUniformResourceIndex(srrhi::CommonConsts::SAMPLER_ANISOTROPIC_CLAMP_INDEX)];
        float3 refractedColor = g_OpaqueColor.SampleLevel(clampSam, refractUV, lod).rgb;

        // --- Volume Attenuation (Beer-Lambert) ---
        refractedColor = ApplyVolumeAttenuation(refractedColor, length(transmissionRay), mat.m_AttenuationColor, mat.m_AttenuationDistance);

        // --- Base Color Filter (glTF Spec) ---
        refractedColor *= baseColor;

        // --- Fresnel split ---
        // We use the same view-dependent Fresnel for the background blend
        float3 transmitted = refractedColor * (1.0 - lightingInputs.F);
        float3 reflected = directSpecular;

        float3 transmissionLighting = reflected + transmitted;

        // Blend based on transmission factor (diffuse is replaced)
        color = lerp(color, transmissionLighting, mat.m_TransmissionFactor);
    }

    color += emissive;

    // Debug visualizations
    if (g_PerFrame.m_DebugMode != srrhi::CommonConsts::DEBUG_MODE_NONE)
    {
        if (g_PerFrame.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_INSTANCES ||
            g_PerFrame.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_CLUSTERS ||
            g_PerFrame.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_CLUSTER_LOD ||
            g_PerFrame.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_LOD)
        {
            color = GetDebugColor(g_PerFrame.m_DebugMode, input.instanceID, input.lodIndex, input.clusterID);
        }
        else if (g_PerFrame.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_WORLD_NORMALS)
            color = N * 0.5f + 0.5f;
        else if (g_PerFrame.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_ALBEDO)
            color = baseColor;
        else if (g_PerFrame.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_ROUGHNESS)
            color = roughness.xxx;
        else if (g_PerFrame.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_METALLIC)
            color = metallic.xxx;
        else if (g_PerFrame.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_EMISSIVE)
            color = emissive;
        else if (g_PerFrame.m_DebugMode == srrhi::CommonConsts::DEBUG_MODE_STREAMING_MIP)
            color = GetStreamingMipDebugColor(mat.m_AlbedoMinMipIndex, uint2(mat.m_MinMipDimsX, mat.m_MinMipDimsY), input.uv);
    }

    return float4(color, alpha);
}

// The plain forward transparent draw: the shaded colour is blended into the HDR target with alpha.
float4 Forward_PSMain(VSOut input) : SV_TARGET
{
    return ShadeForward(input);
}

#if defined(FORWARD_WBOIT)
struct WboitOut
{
    float4 accum  : SV_TARGET0;   // weighted, premultiplied colour sum (blend ONE, ONE)
    float  reveal : SV_TARGET1;   // alpha for the (1 - alpha) product (blend ZERO, InvSrcColor)
};

// Weighted, Blended OIT gather (McGuire & Bavoil 2013), ported from
// vk_order_independent_transparency/shaders/oitWeighted.frag.glsl. The fragment is forward-shaded exactly as the
// plain path and then weighted by depth and colour so the accumulation is order independent.
WboitOut ForwardWboit_PSMain(VSOut input)
{
    float4 color = ShadeForward(input);
    color.rgb *= color.a;   // premultiply

    // Camera-space distance stands in for the sample's linear view depth; the weight only has to bias nearer
    // fragments, and it cancels in the single-layer case so the composite matches plain alpha blending.
    const float depthZ = length(g_PerFrame.m_CameraPos.xyz - input.worldPos);
    const float distWeight = clamp(0.03 / (1e-5 + pow(depthZ / 200.0, 4.0)), 1e-2, 3e3);

    float alphaWeight = min(1.0, max(max(color.r, color.g), max(color.b, color.a)) * 40.0 + 0.01);
    alphaWeight *= alphaWeight;
    const float weight = alphaWeight * distWeight;

    WboitOut o;
    o.accum  = color * weight;
    o.reveal = color.a;
    return o;
}
#endif // FORWARD_WBOIT

#if defined(FORWARD_LISTOIT)
static const RWStructuredBuffer<uint>           g_OitHead    = srrhi::BasePassInputs::GetOitHead();
static const RWStructuredBuffer<srrhi::OitNode> g_OitNodes   = srrhi::BasePassInputs::GetOitNodes();
static const RWStructuredBuffer<uint>           g_OitCounter = srrhi::BasePassInputs::GetOitCounter();
static const Texture2D<float>                   g_OcclusionDepth = srrhi::BasePassInputs::GetOcclusionDepth();

// Linked-list OIT gather: shades the fragment as the forward path does, then pushes it onto its pixel's list with its
// camera distance. It writes the node pool through a UAV; the HDR colour attachment it is bound to is discarded by
// BlendTargetDiscard, so the return value is unused.
float4 ForwardListOit_PSMain(VSOut input) : SV_TARGET
{
    const uint2 px = uint2(input.Position.xy);

    // This draw's pipeline depth test is not enforced, so the opaque depth is tested here instead: in the
    // reversed-Z buffer a fragment behind the stored surface has a smaller depth and must be dropped.
    if (input.Position.z < g_OcclusionDepth.Load(int3(px, 0)))
    {
        return float4(0.0f, 0.0f, 0.0f, 0.0f);
    }

    const float4 color = ShadeForward(input);
    const uint pixelIndex = px.y * g_PerFrame.m_Width + px.x;

    uint nodeIdx = 0;
    InterlockedAdd(g_OitCounter[0], 1, nodeIdx);
    if (nodeIdx < g_PerFrame.m_OitPoolCount)
    {
        uint prevHead = 0xFFFFFFFFu;
        InterlockedExchange(g_OitHead[pixelIndex], nodeIdx, prevHead);

        srrhi::OitNode node;
        node.color = color;
        node.depth = length(g_PerFrame.m_CameraPos.xyz - input.worldPos);
        node.next  = prevHead;
        g_OitNodes[nodeIdx] = node;
    }
    return float4(0.0f, 0.0f, 0.0f, 0.0f);
}
#endif // FORWARD_LISTOIT

#endif
