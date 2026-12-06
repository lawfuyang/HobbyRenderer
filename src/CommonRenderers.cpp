#include "Renderer.h"
#include "Utilities.h"

#include "shaders/srrhi/cpp/TLASPatch.h"

// Global Render Graph Handles for Transient Resources
RGTextureHandle g_RG_DepthTexture;
RGTextureHandle g_RG_HZBTexture;
RGTextureHandle g_RG_GBufferAlbedo;
RGTextureHandle g_RG_GBufferNormals;
RGTextureHandle g_RG_GBufferGeoNormals;
RGTextureHandle g_RG_GBufferORM;
RGTextureHandle g_RG_GBufferEmissive;
RGTextureHandle g_RG_GBufferMotionVectors;
RGTextureHandle g_RG_HDRColor;
RGTextureHandle g_RG_ExposureTexture;
RGTextureHandle g_RG_VisibilityBuffer;

// ============================================================================
// Renderer Implementations
// ============================================================================

class ClearRenderer : public IRenderer
{
    bool m_NeedHZBClear = false;
public:
    bool Setup(RenderGraph& renderGraph) override
    {
        
        const uint32_t width = g_Renderer.m_RHI->m_SwapchainExtent.x;
        const uint32_t height = g_Renderer.m_RHI->m_SwapchainExtent.y;
        
        // Declare transient depth texture
        if (g_Renderer.m_Mode != RenderingMode::ReferencePathTracer)
        {
            RGTextureDesc desc;
            desc.m_NvrhiDesc.width = width;
            desc.m_NvrhiDesc.height = height;
            desc.m_NvrhiDesc.format = Renderer::DEPTH_FORMAT;
            desc.m_NvrhiDesc.isRenderTarget = true;
            desc.m_NvrhiDesc.debugName = "DepthBuffer_RG";
            desc.m_NvrhiDesc.initialState = nvrhi::ResourceStates::DepthWrite;
            desc.m_NvrhiDesc.keepInitialState = true;
            desc.m_NvrhiDesc.setClearValue(nvrhi::Color{ Renderer::DEPTH_FAR, 0.0f, 0.0f, 0.0f });
            
            renderGraph.DeclareTexture(desc, g_RG_DepthTexture);
        }

        // HDR Color Texture
        {
            RGTextureDesc desc;
            desc.m_NvrhiDesc.width = width;
            desc.m_NvrhiDesc.height = height;
            desc.m_NvrhiDesc.format = g_Renderer.m_Mode == RenderingMode::ReferencePathTracer ? Renderer::PATH_TRACER_HDR_COLOR_FORMAT : Renderer::HDR_COLOR_FORMAT;
            desc.m_NvrhiDesc.debugName = "HDRColorTexture_RG";
            desc.m_NvrhiDesc.isRenderTarget = true;
            desc.m_NvrhiDesc.isUAV = true;
            desc.m_NvrhiDesc.initialState = nvrhi::ResourceStates::RenderTarget;
            desc.m_NvrhiDesc.setClearValue(nvrhi::Color{});
            renderGraph.DeclareTexture(desc, g_RG_HDRColor);
        }
        
        // Declare transient GBuffer textures
        if (g_Renderer.m_Mode != RenderingMode::ReferencePathTracer)
        {
            RGTextureDesc gbufferDesc;
            gbufferDesc.m_NvrhiDesc.width = width;
            gbufferDesc.m_NvrhiDesc.height = height;
            gbufferDesc.m_NvrhiDesc.isRenderTarget = true;
            gbufferDesc.m_NvrhiDesc.initialState = nvrhi::ResourceStates::RenderTarget;
            gbufferDesc.m_NvrhiDesc.keepInitialState = true;
            gbufferDesc.m_NvrhiDesc.setClearValue(nvrhi::Color{});
            
            // Albedo: RGBA8
            gbufferDesc.m_NvrhiDesc.format = Renderer::GBUFFER_ALBEDO_FORMAT;
            gbufferDesc.m_NvrhiDesc.debugName = "GBufferAlbedo_RG";
            renderGraph.DeclareTexture(gbufferDesc, g_RG_GBufferAlbedo);
            
            // Normals: RG16_FLOAT
            gbufferDesc.m_NvrhiDesc.format = Renderer::GBUFFER_NORMALS_FORMAT;
            gbufferDesc.m_NvrhiDesc.debugName = "GBufferNormals_RG";
            renderGraph.DeclareTexture(gbufferDesc, g_RG_GBufferNormals);

            // Geo Normals: RG16_FLOAT (geometric primitive normal, no normal map)
            gbufferDesc.m_NvrhiDesc.format = Renderer::GBUFFER_NORMALS_FORMAT;
            gbufferDesc.m_NvrhiDesc.debugName = "GBufferGeoNormals_RG";
            renderGraph.DeclareTexture(gbufferDesc, g_RG_GBufferGeoNormals);

            // ORM: RGBA8
            gbufferDesc.m_NvrhiDesc.format = Renderer::GBUFFER_ORM_FORMAT;
            gbufferDesc.m_NvrhiDesc.debugName = "GBufferORM_RG";
            renderGraph.DeclareTexture(gbufferDesc, g_RG_GBufferORM);
            
            // Emissive: RGBA8
            gbufferDesc.m_NvrhiDesc.format = Renderer::GBUFFER_EMISSIVE_FORMAT;
            gbufferDesc.m_NvrhiDesc.debugName = "GBufferEmissive_RG";
            renderGraph.DeclareTexture(gbufferDesc, g_RG_GBufferEmissive);
            
            // Motion Vectors: RG16_FLOAT
            gbufferDesc.m_NvrhiDesc.isUAV = true;  // Required by REBLUR. it binds it as UAV, but does not modify it internally
            gbufferDesc.m_NvrhiDesc.format = Renderer::GBUFFER_MOTION_FORMAT;
            gbufferDesc.m_NvrhiDesc.debugName = "GBufferMotion_RG";
            renderGraph.DeclareTexture(gbufferDesc, g_RG_GBufferMotionVectors);
        }

        // Visibility buffer: one id per pixel for the cluster resolve. R32_UINT, render target only; the resolve
        // (not part of this pass) reads it. Not declared in the reference path tracer, which has no raster pass.
        if (g_Renderer.m_Mode != RenderingMode::ReferencePathTracer)
        {
            RGTextureDesc desc;
            desc.m_NvrhiDesc.width = width;
            desc.m_NvrhiDesc.height = height;
            desc.m_NvrhiDesc.format = nvrhi::Format::R32_UINT;
            desc.m_NvrhiDesc.debugName = "VisibilityBuffer_RG";
            desc.m_NvrhiDesc.isRenderTarget = true;
            // clearTextureUInt takes the UAV path only for a UAV texture; the render-target path would call
            // ClearRenderTargetView with float values on an integer format, which D3D12 rejects.
            desc.m_NvrhiDesc.isUAV = true;
            desc.m_NvrhiDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
            desc.m_NvrhiDesc.keepInitialState = true;
            renderGraph.DeclareTexture(desc, g_RG_VisibilityBuffer);
        }

        // HZB Texture (Persistent)
        if (g_Renderer.m_Mode != RenderingMode::ReferencePathTracer)
        {
            uint32_t sw = width;
            uint32_t sh = height;
            uint32_t hzbWidth = NextLowerPow2(sw);
            uint32_t hzbHeight = NextLowerPow2(sh);
            hzbWidth = hzbWidth > sw ? hzbWidth >> 1 : hzbWidth;
            hzbHeight = hzbHeight > sh ? hzbHeight >> 1 : hzbHeight;
            uint32_t maxDim = std::max(hzbWidth, hzbHeight);
            uint32_t mipLevels = 0;
            while (maxDim > 0) {
                mipLevels++;
                maxDim >>= 1;
            }

            RGTextureDesc hzbDesc;
            hzbDesc.m_NvrhiDesc.width = hzbWidth;
            hzbDesc.m_NvrhiDesc.height = hzbHeight;
            hzbDesc.m_NvrhiDesc.mipLevels = mipLevels;
            hzbDesc.m_NvrhiDesc.format = nvrhi::Format::R32_FLOAT;
            hzbDesc.m_NvrhiDesc.debugName = "HZB";
            hzbDesc.m_NvrhiDesc.isUAV = true;
            hzbDesc.m_NvrhiDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
            
            m_NeedHZBClear = renderGraph.DeclarePersistentTexture(hzbDesc, g_RG_HZBTexture);
        }

        {
            RGTextureDesc desc;
            desc.m_NvrhiDesc.width = 1;
            desc.m_NvrhiDesc.height = 1;
            desc.m_NvrhiDesc.format = nvrhi::Format::R32_FLOAT;
            desc.m_NvrhiDesc.debugName = "ExposureTexture_RG";
            desc.m_NvrhiDesc.isUAV = true;
            desc.m_NvrhiDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
            renderGraph.DeclarePersistentTexture(desc, g_RG_ExposureTexture);
        }

        return true;
    }
    
    void Render(nvrhi::CommandListHandle commandList, const RenderGraph& renderGraph) override
    {
        

        // Get transient resources from render graph
        nvrhi::TextureHandle hdrColor = renderGraph.GetTexture(g_RG_HDRColor, RGResourceAccessMode::Write);
        commandList->clearTextureFloat(hdrColor, nvrhi::AllSubresources, nvrhi::Color{});

        if (g_Renderer.m_Mode != RenderingMode::ReferencePathTracer)
        {
            nvrhi::TextureHandle depthTexture = renderGraph.GetTexture(g_RG_DepthTexture, RGResourceAccessMode::Write);
            nvrhi::TextureHandle gbufferAlbedo = renderGraph.GetTexture(g_RG_GBufferAlbedo, RGResourceAccessMode::Write);
            nvrhi::TextureHandle gbufferNormals = renderGraph.GetTexture(g_RG_GBufferNormals, RGResourceAccessMode::Write);
            nvrhi::TextureHandle gbufferGeoNormals = renderGraph.GetTexture(g_RG_GBufferGeoNormals, RGResourceAccessMode::Write);
            nvrhi::TextureHandle gbufferORM = renderGraph.GetTexture(g_RG_GBufferORM, RGResourceAccessMode::Write);
            nvrhi::TextureHandle gbufferEmissive = renderGraph.GetTexture(g_RG_GBufferEmissive, RGResourceAccessMode::Write);
            nvrhi::TextureHandle gbufferMotion = renderGraph.GetTexture(g_RG_GBufferMotionVectors, RGResourceAccessMode::Write);

            // Clear depth for reversed-Z (clear to 0.0f) and stencil to 0
            commandList->clearDepthStencilTexture(depthTexture, nvrhi::AllSubresources, true, Renderer::DEPTH_FAR, true, 0);

            // clear gbuffers
            commandList->clearTextureFloat(gbufferAlbedo, nvrhi::AllSubresources, nvrhi::Color{});
            commandList->clearTextureFloat(gbufferNormals, nvrhi::AllSubresources, nvrhi::Color{});
            commandList->clearTextureFloat(gbufferGeoNormals, nvrhi::AllSubresources, nvrhi::Color{});
            commandList->clearTextureFloat(gbufferORM, nvrhi::AllSubresources, nvrhi::Color{});
            commandList->clearTextureFloat(gbufferEmissive, nvrhi::AllSubresources, nvrhi::Color{});
            commandList->clearTextureFloat(gbufferMotion, nvrhi::AllSubresources, nvrhi::Color{});

            // Zero means "no surface" for the id decode, so the target is cleared every frame.
            if (g_Renderer.m_Mode != RenderingMode::ReferencePathTracer)
            {
                nvrhi::TextureHandle visibility = renderGraph.GetTexture(g_RG_VisibilityBuffer, RGResourceAccessMode::Write);
                commandList->clearTextureUInt(visibility, nvrhi::AllSubresources, 0);
            }

            if (m_NeedHZBClear)
            {
                nvrhi::TextureHandle hzbTexture = renderGraph.GetTexture(g_RG_HZBTexture, RGResourceAccessMode::Write);
                commandList->clearTextureFloat(hzbTexture, nvrhi::AllSubresources, nvrhi::Color{ Renderer::DEPTH_FAR, 0.0f, 0.0f, 0.0f });
            }
        }
    }
    const char* GetName() const override { return "Clear"; }
};

class TLASRenderer : public IRenderer
{
public:
    bool Setup(RenderGraph& renderGraph) override
    {
        
        Scene& scene = g_Renderer.m_Scene;

        if (!scene.m_TLAS || !scene.m_RTInstanceDescBuffer || scene.m_RTInstanceDescs.empty())
            return false;

        // The reference path tracer traces the LOD 0 acceleration structures the scene was loaded with, because it
        // reads the vertex and index buffers at LOD 0's offsets. Patching an instance to a reduced cluster LOD
        // therefore hands it triangles of a different mesh level, which shades as scattered, wrongly-lit triangles.
        // The patch leaves those addresses in the GPU copy of the instance descriptions, and nothing in this mode
        // rebuilds the TLAS, so the one thing this pass still has to do here is put every instance back on the LOD 0
        // acceleration structure it was created with - once, when the mode was entered.
        if (g_Renderer.m_Mode == RenderingMode::ReferencePathTracer)
            return g_Renderer.m_bRestoreLOD0TLAS;

        // The TLAS is only consumed by ray tracing. With RTXDI, SHARC, RTAO and RT shadows all out of the
        // frame, the per-frame LOD patch and rebuild have no reader and are pure cost.
        if (!g_Renderer.IsRTShadowEnabled() && !g_Renderer.IsReSTIRDIUsed() && !g_Renderer.IsSHARCUsed() &&
            !g_Renderer.IsRTAOUsed())
            return false;

        return true;
    }

    void Render(nvrhi::CommandListHandle commandList, const RenderGraph& renderGraph) override
    {
        
        Scene& scene = g_Renderer.m_Scene;

        // The CPU copy of the instance descriptions still names each instance's LOD 0 accel struct: only the GPU copy
        // is rewritten by the patch below. Uploading it and rebuilding is what undoes a raster frame's LOD choice.
        if (g_Renderer.m_Mode == RenderingMode::ReferencePathTracer)
        {
            PROFILE_GPU_SCOPED("TLAS LOD 0 Restore", commandList);

            commandList->writeBuffer(scene.m_RTInstanceDescBuffer, scene.m_RTInstanceDescs.data(),
                                     scene.m_RTInstanceDescs.size() * sizeof(nvrhi::rt::InstanceDesc));
            commandList->buildTopLevelAccelStructFromBuffer(scene.m_TLAS, scene.m_RTInstanceDescBuffer, 0,
                                                            (uint32_t)scene.m_RTInstanceDescs.size());
            g_Renderer.m_bRestoreLOD0TLAS = false;
            return;
        }

        // ── TLAS Patch ────────────────────────────────────────────────────────
        // Dispatch TLASPatch_CS to write the correct per-LOD BLAS address and
        // m_LODIndex for each instance, using the LOD indices written by the
        // GPU culling passes into m_InstanceLODBuffer.
        if (scene.m_BLASAddressBuffer && scene.m_InstanceLODBuffer)
        {
            PROFILE_GPU_SCOPED("TLAS Patch", commandList);

            const uint32_t numInstances = (uint32_t)scene.m_InstanceData.size();
            const uint32_t dispatchX = DivideAndRoundUp(numInstances, 64u);

            srrhi::TLASPatchInputs inputs;
            inputs.m_PC.SetInstanceCount(numInstances);
            inputs.SetBLASAddresses(scene.m_BLASAddressBuffer);
            inputs.SetInstanceLOD(scene.m_InstanceLODBuffer);
            inputs.SetRTInstanceDescs(scene.m_RTInstanceDescBuffer);
            inputs.SetInstanceData(scene.m_InstanceDataBuffer);

            Renderer::RenderPassParams params;
            params.commandList           = commandList;
            params.shaderID              = ShaderID::TLASPATCH_TLASPATCH_CSMAIN;
            params.bindingSetDesc        = Renderer::CreateBindingSetDesc(inputs);
            params.bIncludeBindlessResources = false;
            params.pushConstants         = &inputs.m_PC;
            params.pushConstantsSize     = srrhi::TLASPatchInputs::PushConstantBytes;
            params.dispatchParams        = { .x = dispatchX, .y = 1, .z = 1 };
            g_Renderer.AddComputePass(params);
        }

        // ── TLAS Build ────────────────────────────────────────────────────────
        // Always rebuild TLAS after TLASPatch_CS because LOD changes swap the
        // per-instance BLAS addresses every frame, even when transforms are
        // unchanged.  Without a rebuild the TLAS would keep referencing stale
        // BLAS pointers, causing primitive-index mismatches in RT shaders.
        {
            commandList->buildTopLevelAccelStructFromBuffer(
                scene.m_TLAS,
                scene.m_RTInstanceDescBuffer,
                0,
                (uint32_t)scene.m_RTInstanceDescs.size()
            );
        }
    }

    const char* GetName() const override { return "TLAS Update"; }
};

REGISTER_RENDERER(ClearRenderer);
REGISTER_RENDERER(TLASRenderer);
