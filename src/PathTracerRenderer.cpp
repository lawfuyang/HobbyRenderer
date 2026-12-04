#include "Renderer.h"
#include "CommonResources.h"
#include "Utilities.h"
#include "shaders/srrhi/cpp/PathTracer.h"

extern RGTextureHandle g_RG_HDRColor;

class PathTracerRenderer : public IRenderer
{
    RGTextureHandle m_AccumulationBuffer;
    uint32_t m_AccumulationIndex = 0;

    // Emissive triangles as (instance, primitive), one entry per LOD 0 triangle of an emissive material.
    // Built on the first path-traced frame - the pass is only scheduled in path tracer mode, so a scene that
    // is only ever rasterised never pays for it - and dropped by PostSceneLoad when a scene replaces another.
    // A light names its instance, so animated transforms and scales are read at sample time: no rebuild.
    // `m_EmissiveTriangleAlias` is the Vose alias table built over their selection luminances, so the shader
    // can pick one in proportion to how much it emits instead of uniformly over tens of thousands of triangles.
    nvrhi::BufferHandle m_EmissiveTriangleLights;
    nvrhi::BufferHandle m_EmissiveTriangleAlias;
    uint32_t m_EmissiveTriangleLightCount = 0;
    float m_EmissiveTriangleSelectionTotal = 0.0f;
    bool m_bEmissiveTriangleLightsBuilt = false;

public:
    void PostSceneLoad() override
    {
        // The list names instances and triangles of the scene that is being replaced.
        m_EmissiveTriangleLights = nullptr;
        m_EmissiveTriangleAlias = nullptr;
        m_EmissiveTriangleLightCount = 0;
        m_EmissiveTriangleSelectionTotal = 0.0f;
        m_bEmissiveTriangleLightsBuilt = false;
    }

    bool Setup(RenderGraph& renderGraph) override
    {
        RGTextureDesc desc;
        desc.m_NvrhiDesc.width = g_Renderer.m_RHI->m_SwapchainExtent.x;
        desc.m_NvrhiDesc.height = g_Renderer.m_RHI->m_SwapchainExtent.y;
        desc.m_NvrhiDesc.format = nvrhi::Format::RGBA32_FLOAT;
        desc.m_NvrhiDesc.isUAV = true;
        desc.m_NvrhiDesc.debugName = "AccumulationBuffer";
        desc.m_NvrhiDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
        renderGraph.DeclarePersistentTexture(desc, m_AccumulationBuffer);

        renderGraph.WriteTexture(g_RG_HDRColor);
        return true;
    }

    void Render(nvrhi::CommandListHandle commandList, const RenderGraph& renderGraph) override
    {
        PROFILE_FUNCTION();

        // This pass only runs in path tracer mode, so the light list is built here rather than in
        // PostSceneLoad: nothing is paid for a scene that is only ever rasterised.
        if (!m_bEmissiveTriangleLightsBuilt)
        {
            BuildEmissiveTriangleLights(commandList);
            m_bEmissiveTriangleLightsBuilt = true;
        }

        nvrhi::TextureHandle hdrColor = renderGraph.GetTexture(g_RG_HDRColor, RGResourceAccessMode::Write);
        nvrhi::TextureHandle accumBuffer = renderGraph.GetTexture(m_AccumulationBuffer, RGResourceAccessMode::Write);
        const nvrhi::TextureDesc& hdrDesc = hdrColor->getDesc();

        // Camera change detection
        bool reset = false;
        if (memcmp(&g_Renderer.m_Scene.m_View.m_MatWorldToClipNoOffset, &g_Renderer.m_Scene.m_ViewPrev.m_MatWorldToClipNoOffset, sizeof(Matrix)) != 0)
        {
            reset = true;
        }

        if (reset)
        {
            m_AccumulationIndex = 0;
        }

        // Pause animations
        g_Renderer.m_EnableAnimations = false;

        const nvrhi::BufferDesc pathTracerCBD = nvrhi::utils::CreateVolatileConstantBufferDesc(sizeof(srrhi::PathTracerConstants), "PathTracerCB", 1);
        const nvrhi::BufferHandle pathTracerCB = g_Renderer.m_RHI->m_NvrhiDevice->createBuffer(pathTracerCBD);

        srrhi::PathTracerConstants cb;
        cb.SetView(g_Renderer.m_Scene.m_View);
        cb.SetCameraPos(DirectX::XMFLOAT4{ g_Renderer.m_Scene.m_Camera.GetPosition().x, g_Renderer.m_Scene.m_Camera.GetPosition().y, g_Renderer.m_Scene.m_Camera.GetPosition().z, 1.0f });
        cb.SetLightCount(g_Renderer.m_Scene.m_LightCount);
        cb.SetEmissiveTriangleLightCount(m_EmissiveTriangleLightCount);
        cb.SetEmissiveTriangleSelectionTotal(m_EmissiveTriangleSelectionTotal);
        cb.SetAccumulationIndex(m_AccumulationIndex);
        cb.SetFrameIndex(g_Renderer.m_FrameNumber);
        cb.SetMaxBounces(g_Renderer.m_PathTracerMaxBounces);
        cb.SetJitter(DirectX::XMFLOAT2{ Halton(m_AccumulationIndex + 1, 2) - 0.5f, Halton(m_AccumulationIndex + 1, 3) - 0.5f });
        cb.SetSunDirection(g_Renderer.m_Scene.GetSunDirection());
        {
            // Sun angular radius for soft shadows — use the directional light's m_AngularSize field.
            // the last light is guaranteed to be a directional light (ensured by SortLightsAddDefaultDirectionalLight).
            const float angularSizeDeg = !g_Renderer.m_Scene.m_Lights.empty()
                ? g_Renderer.m_Scene.m_Lights.back().m_AngularSize
                : 0.533f; // fallback to real sun size in degrees
            const float halfAngleRad = angularSizeDeg * 0.5f * (DirectX::XM_PI / 180.0f);
            cb.SetCosSunAngularRadius(cosf(halfAngleRad));
        }

        commandList->writeBuffer(pathTracerCB, &cb, sizeof(cb), 0);

        srrhi::PathTracerInputs ptInputs;
        ptInputs.SetPathTracerCB(pathTracerCB);
        ptInputs.SetSceneAS(g_Renderer.m_Scene.m_TLAS);
        ptInputs.SetLights(g_Renderer.m_Scene.m_LightBuffer);
        ptInputs.SetInstances(g_Renderer.m_Scene.m_InstanceDataBuffer);
        ptInputs.SetMeshData(g_Renderer.m_Scene.m_MeshDataBuffer);
        ptInputs.SetMaterials(g_Renderer.m_Scene.m_MaterialConstantsBuffer);
        ptInputs.SetIndices(g_Renderer.m_Scene.m_IndexBuffer);
        ptInputs.SetVertices(g_Renderer.m_Scene.m_VertexBufferQuantized);
        ptInputs.SetEmissiveTriangleLights(m_EmissiveTriangleLights);
        ptInputs.SetEmissiveTriangleAlias(m_EmissiveTriangleAlias);
        ptInputs.SetOutput(hdrColor, 0);
        ptInputs.SetAccumulation(accumBuffer, 0);
        nvrhi::BindingSetDesc bset = Renderer::CreateBindingSetDesc(ptInputs);

        Renderer::RenderPassParams params{
            .commandList = commandList,
            .shaderID = ShaderID::PATHTRACER_PATHTRACER_CSMAIN_PATH_TRACER_MODE_1,
            .bindingSetDesc = bset,
            .dispatchParams = {
                .x = DivideAndRoundUp(hdrDesc.width, 16),
                .y = DivideAndRoundUp(hdrDesc.height, 16),
                .z = 1
            }
        };

        g_Renderer.AddComputePass(params);

        m_AccumulationIndex++;
    }

    const char* GetName() const override { return "ReferencePathTracer"; }

private:
    static float EmissiveLuminance(const Vector4& factor)
    {
        return 0.2126f * factor.x + 0.7152f * factor.y + 0.0722f * factor.z;
    }

    // One (instance, primitive) entry per LOD 0 triangle of an emissive instance, plus the alias table that
    // turns a uniform into a weighted pick of one of them. The upload rides the frame's own command list, ahead
    // of the dispatch that reads it.
    void BuildEmissiveTriangleLights(nvrhi::CommandListHandle commandList)
    {
        const Scene& scene = g_Renderer.m_Scene;
        std::vector<Vector2U> triangles;
        std::vector<double> weights; // parallel to `triangles`

        for (uint32_t instanceIndex = 0; instanceIndex < static_cast<uint32_t>(scene.m_InstanceData.size()); ++instanceIndex)
        {
            const srrhi::PerInstanceData& instance = scene.m_InstanceData[instanceIndex];
            if (instance.m_MaterialIndex == UINT32_MAX)
                continue; // no material - nothing emits

            const srrhi::MaterialConstants& material = scene.m_Materials.at(instance.m_MaterialIndex).m_GPU;
            const float luminance = EmissiveLuminance(material.m_EmissiveFactor);
            if (luminance <= 0.0f)
                continue;

            // Only the instances whose material emitted when the scene loaded were measured (see
            // CreateAndUploadGpuBuffers), so an empty entry means this instance is not an emitter.
            SDL_assert(instanceIndex < scene.m_InstanceEmissiveTriangleAreas.size());
            const std::vector<float>& areas = scene.m_InstanceEmissiveTriangleAreas[instanceIndex];
            if (areas.empty())
                continue;

            for (uint32_t primitive = 0; primitive < static_cast<uint32_t>(areas.size()); ++primitive)
            {
                triangles.push_back(Vector2U{ instanceIndex, primitive });
                // Must match EmissiveSelectionWeight in PathTracer.hlsl: the pdf of a sample divides by the total
                // of exactly this product.
                weights.push_back(static_cast<double>(luminance) * areas[primitive]);
            }
        }

        m_EmissiveTriangleLightCount = static_cast<uint32_t>(triangles.size());

        double weightSum = 0.0;
        for (const double weight : weights)
            weightSum += weight;
        m_EmissiveTriangleSelectionTotal = static_cast<float>(weightSum);

        // Vose alias table: bin i keeps itself with probability alias[i].x and takes alias[i].y otherwise, which
        // reproduces P(i) = weight[i] / weightSum while costing the shader one fetch per pick.
        std::vector<Vector2> alias(triangles.size(), Vector2{ 1.0f, 0.0f });
        if (weightSum > 0.0)
        {
            const size_t count = triangles.size();
            std::vector<float> scaled(count);
            std::vector<uint32_t> small, large;
            small.reserve(count);
            large.reserve(count);
            for (size_t i = 0; i < count; ++i)
            {
                scaled[i] = static_cast<float>(weights[i] / weightSum * static_cast<double>(count));
                (scaled[i] < 1.0f ? small : large).push_back(static_cast<uint32_t>(i));
            }
            while (!small.empty() && !large.empty())
            {
                const uint32_t l = small.back();
                small.pop_back();
                const uint32_t g = large.back();
                large.pop_back();
                alias[l] = Vector2{ scaled[l], static_cast<float>(g) };
                scaled[g] = (scaled[g] + scaled[l]) - 1.0f; // g keeps the leftover probability
                (scaled[g] < 1.0f ? small : large).push_back(g);
            }
            for (const uint32_t remainder : large)
                alias[remainder] = Vector2{ 1.0f, static_cast<float>(remainder) };
            for (const uint32_t remainder : small)
                alias[remainder] = Vector2{ 1.0f, static_cast<float>(remainder) };
        }

        SDL_Log("[PathTracer] Emissive triangle lights: %u triangle(s), selection total %.6g",
                m_EmissiveTriangleLightCount, m_EmissiveTriangleSelectionTotal);

        // Always one element: the shader binds these unconditionally, and a scene can have no emitters.
        nvrhi::BufferDesc desc;
        desc.byteSize      = std::max<size_t>(triangles.size(), 1) * sizeof(Vector2U);
        desc.structStride  = sizeof(Vector2U);
        desc.canHaveUAVs   = true;
        desc.debugName     = "PathTracer Emissive Triangles";
        m_EmissiveTriangleLights = g_Renderer.m_RHI->m_NvrhiDevice->createBuffer(desc);
        SDL_assert(m_EmissiveTriangleLights != nullptr);

        desc.byteSize     = std::max<size_t>(alias.size(), 1) * sizeof(Vector2);
        desc.structStride = sizeof(Vector2);
        desc.debugName    = "PathTracer Emissive Triangle Alias";
        m_EmissiveTriangleAlias = g_Renderer.m_RHI->m_NvrhiDevice->createBuffer(desc);
        SDL_assert(m_EmissiveTriangleAlias != nullptr);

        if (!triangles.empty())
        {
            commandList->writeBuffer(m_EmissiveTriangleLights, triangles.data(), triangles.size() * sizeof(Vector2U), 0);
            commandList->writeBuffer(m_EmissiveTriangleAlias, alias.data(), alias.size() * sizeof(Vector2), 0);
        }
    }
};

REGISTER_RENDERER(PathTracerRenderer);
