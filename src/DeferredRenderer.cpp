#include "Renderer.h"
#include "CommonResources.h"
#include "Utilities.h"
#include "shaders/srrhi/cpp/DeferredLighting.h"

extern RGTextureHandle g_RG_DepthTexture;
extern RGTextureHandle g_RG_GBufferAlbedo;
extern RGTextureHandle g_RG_GBufferNormals;
extern RGTextureHandle g_RG_GBufferORM;
extern RGTextureHandle g_RG_GBufferEmissive;
extern RGTextureHandle g_RG_GBufferMotionVectors;
extern RGTextureHandle g_RG_HDRColor;
extern RGTextureHandle g_RG_RTXDIDIComposited;   // CompositingPass output — final DI + emissive composite
extern RGTextureHandle g_RG_SHARCIndirect;       // SHARCQuery output — packed demodulated indirect radiance
extern RGTextureHandle g_RG_SHARCIndirectDenoised; // the same image after the SHARC NRD instance
extern RGTextureHandle g_RG_RTAOOutput;          // RTAO denoised AO, read by the indirect paths
extern RGTextureHandle g_RG_RTAODebug;           // RTAO panel sub-view, read by DEBUG_MODE_RTAO



class DeferredRenderer : public IRenderer
{
public:
    bool Setup(RenderGraph& renderGraph) override
    {
        renderGraph.ReadTexture(g_RG_DepthTexture);
        renderGraph.ReadTexture(g_RG_GBufferAlbedo);
        renderGraph.ReadTexture(g_RG_GBufferNormals);
        renderGraph.ReadTexture(g_RG_GBufferORM);
        renderGraph.ReadTexture(g_RG_GBufferEmissive);
        renderGraph.ReadTexture(g_RG_GBufferMotionVectors);

        renderGraph.WriteTexture(g_RG_HDRColor);

        // Read each indirect output only when its renderer runs this frame. A debug view schedules neither
        // pass, and reading an undeclared render-graph resource is a hard error.
        if (g_Renderer.IsReSTIRDIUsed())
            renderGraph.ReadTexture(g_RG_RTXDIDIComposited);

        if (g_Renderer.IsSHARCUsed())
            renderGraph.ReadTexture(g_Renderer.IsSHARCIndirectDenoised() ? g_RG_SHARCIndirectDenoised : g_RG_SHARCIndirect);

        if (g_Renderer.IsAOUsed())
            renderGraph.ReadTexture(g_RG_RTAOOutput);

        if (Config::Get().m_DebugMode == static_cast<int>(srrhi::CommonConsts::DEBUG_MODE_RTAO) &&
            g_RG_RTAODebug.IsValid())
            renderGraph.ReadTexture(g_RG_RTAODebug);

        return true;
    }
    
    void Render(nvrhi::CommandListHandle commandList, const RenderGraph& renderGraph) override
    {
        PROFILE_FUNCTION();
        
        nvrhi::DeviceHandle device = g_Renderer.m_RHI->m_NvrhiDevice;

        nvrhi::TextureHandle depthTexture = renderGraph.GetTexture(g_RG_DepthTexture, RGResourceAccessMode::Read);
        nvrhi::TextureHandle gbufferAlbedo = renderGraph.GetTexture(g_RG_GBufferAlbedo, RGResourceAccessMode::Read);
        nvrhi::TextureHandle gbufferNormals = renderGraph.GetTexture(g_RG_GBufferNormals, RGResourceAccessMode::Read);
        nvrhi::TextureHandle gbufferORM = renderGraph.GetTexture(g_RG_GBufferORM, RGResourceAccessMode::Read);
        nvrhi::TextureHandle gbufferEmissive = renderGraph.GetTexture(g_RG_GBufferEmissive, RGResourceAccessMode::Read);
        nvrhi::TextureHandle gbufferMotionVectors = renderGraph.GetTexture(g_RG_GBufferMotionVectors, RGResourceAccessMode::Read);
        nvrhi::TextureHandle hdrColor = renderGraph.GetTexture(g_RG_HDRColor, RGResourceAccessMode::Write);

        const Vector3 camPos = g_Renderer.m_Scene.m_Camera.GetPosition();
        float skyVisFarPlane = g_Renderer.m_Scene.GetSceneBoundingRadius();


        // Deferred CB
        const nvrhi::BufferDesc deferredCBD = nvrhi::utils::CreateVolatileConstantBufferDesc(sizeof(srrhi::DeferredLightingConstants), "DeferredCB", 1);
        const nvrhi::BufferHandle deferredCB = device->createBuffer(deferredCBD);

        srrhi::DeferredLightingConstants dcb;
        dcb.SetView(g_Renderer.m_Scene.m_View);
        dcb.SetCameraPos(DirectX::XMFLOAT4{ camPos.x, camPos.y, camPos.z, 1.0f });
        dcb.SetSunDirection(g_Renderer.m_Scene.GetSunDirection());
        dcb.SetEnableSky(g_Renderer.m_EnableSky ? 1 : 0);
        dcb.SetLightCount(g_Renderer.m_Scene.m_LightCount);
        // RT shadows are ray-traced against the scene TLAS
        dcb.SetEnableRTShadows(g_Renderer.IsRTShadowEnabled() ? 1 : 0);
        dcb.SetDebugMode(Config::Get().m_DebugMode);
        dcb.SetUseReSTIRDI(g_Renderer.IsReSTIRDIUsed() ? 1u : 0u);
        dcb.SetUseReSTIRDIDenoised(0u); // compositing is done by CompositingPass
        dcb.SetIndirectLightingMode(g_Renderer.m_IndirectLightingTechnique);
        dcb.SetUseRTAO(g_Renderer.IsAOUsed() ? 1u : 0u);
        dcb.SetAOStrength(Config::Get().m_AOStrength);
        commandList->writeBuffer(deferredCB, &dcb, sizeof(dcb), 0);

        // t8: RTXDI composited output (DI + emissive, already remodulated by CompositingPass)
        nvrhi::TextureHandle rtxdiComposited = g_Renderer.IsReSTIRDIUsed()
            ? renderGraph.GetTexture(g_RG_RTXDIDIComposited, RGResourceAccessMode::Read)
            : CommonResources::GetInstance().DefaultTextureBlack;

        // t14: SHARC indirect radiance (the query's image, denoised when the denoiser ran; black fallback when
        // SHARC is inactive). This is the whole indirect term in both SHARC modes.
        nvrhi::TextureHandle sharcIndirect =
            g_Renderer.IsSHARCUsed()
            ? renderGraph.GetTexture(g_Renderer.IsSHARCIndirectDenoised() ? g_RG_SHARCIndirectDenoised : g_RG_SHARCIndirect,
                                     RGResourceAccessMode::Read)
            : CommonResources::GetInstance().DefaultTextureBlack;

        nvrhi::TextureHandle rtao = g_Renderer.IsAOUsed()
            ? renderGraph.GetTexture(g_RG_RTAOOutput, RGResourceAccessMode::Read)
            : CommonResources::GetInstance().DefaultTextureWhite;

        nvrhi::TextureHandle rtaoDebug =
            (Config::Get().m_DebugMode == static_cast<int>(srrhi::CommonConsts::DEBUG_MODE_RTAO) &&
             g_RG_RTAODebug.IsValid())
            ? renderGraph.GetTexture(g_RG_RTAODebug, RGResourceAccessMode::Read)
            : CommonResources::GetInstance().DefaultTextureBlack;

        srrhi::DeferredLightingInputs dlInputs;
        dlInputs.SetDeferredCB(deferredCB);
        dlInputs.SetGBufferAlbedo(gbufferAlbedo);
        dlInputs.SetGBufferNormals(gbufferNormals);
        dlInputs.SetGBufferORM(gbufferORM);
        dlInputs.SetGBufferEmissive(gbufferEmissive);
        dlInputs.SetGBufferMotion(gbufferMotionVectors);
        dlInputs.SetDepth(depthTexture);
        dlInputs.SetSceneAS(g_Renderer.m_Scene.m_TLAS);
        dlInputs.SetLights(g_Renderer.m_Scene.m_LightBuffer);
        dlInputs.SetInstances(g_Renderer.m_Scene.m_InstanceDataBuffer);
        dlInputs.SetMaterials(g_Renderer.m_Scene.m_MaterialConstantsBuffer);
        dlInputs.SetVertices(g_Renderer.m_Scene.m_VertexBufferQuantized);
        dlInputs.SetMeshData(g_Renderer.m_Scene.m_MeshDataBuffer);
        dlInputs.SetIndices(g_Renderer.m_Scene.m_IndexBuffer);
        dlInputs.SetRTXDIDIComposited(rtxdiComposited);
        dlInputs.SetSHARCIndirect(sharcIndirect);
        dlInputs.SetRTAODenoisedAO(rtao);
        dlInputs.SetRTAODebug(rtaoDebug);

        nvrhi::BindingSetDesc bset = Renderer::CreateBindingSetDesc(dlInputs);

        nvrhi::FramebufferDesc fbDesc;
        fbDesc.addColorAttachment(hdrColor);
        fbDesc.setDepthAttachment(depthTexture);

        // Depth is only sampled here (depth test and depth writes are off, the stencil test reads it), so the
        // attachment is read-only. That is also what the graph needs to know: this pass is not the depth buffer's
        // writer, and declaring it as one would order every later reader behind it.
        fbDesc.depthAttachment.isReadOnly = true;

        nvrhi::FramebufferHandle framebuffer = device->createFramebuffer(fbDesc);

        // Surfaces Pass (Stencil == 1)
        nvrhi::DepthStencilState ds;
        ds.depthTestEnable = false;
        ds.depthWriteEnable = false;
        ds.stencilEnable = true;
        ds.stencilRefValue = 1;
        ds.frontFaceStencil.stencilFunc = nvrhi::ComparisonFunc::Equal;

        Renderer::RenderPassParams params{
            .commandList = commandList,
            .shaderID = ShaderID::DEFERREDLIGHTING_DEFERREDLIGHTING_PSMAIN,
            .bindingSetDesc = bset,
            .framebuffer = framebuffer,
            .depthStencilState = &ds
        };

        g_Renderer.AddFullScreenPass(params);
    }

    const char* GetName() const override { return "Deferred"; }
};

REGISTER_RENDERER(DeferredRenderer);
