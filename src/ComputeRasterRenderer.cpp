/*
	The compute software raster (docs/visibility_buffer_implementation_plan.md, phase 7), in two passes: a kernel
	that finds the samples the routed clusters cover and keeps the nearest one per pixel in a coverage key, and a
	full-screen replay that hands each key back to the hardware as that pixel's depth and id.

	Off by default, on purpose. It is correct - routing 78 % of an animation scene's clusters still matches the mesh
	path to one pixel in two million - but it is slower: +5.7 % GPU time at a 2 px routing threshold, +15 % at 8 px,
	a wash on the textured scene. The waste it removes is helper lanes, and the id raster has almost none: its pixel
	shader is a single uint store (31 M of Bistro's 8,192 M instructions), while this path adds a dispatch, a barrier
	and a per-sample coverage write. See Config::m_bComputeRaster for the numbers.
*/

#include "Renderer.h"
#include "CommonResources.h"
#include "BasePassCommon.h"
#include "Config.h"
#include "Utilities.h"
#include "shaders/srrhi/cpp/BasePass.h"
#include "shaders/srrhi/cpp/ClusterComputeRaster.h"
#include "shaders/srrhi/cpp/ComputeRasterReplay.h"

extern RGTextureHandle g_RG_VisibilityBuffer;
extern RGTextureHandle g_RG_DepthTexture;

// The compute software raster's shared transient: one 64-bit coverage key per pixel, written by the dispatch and
// read by the replay, so the render graph puts the barrier between them.
RGBufferHandle g_RG_ComputeRasterCoverage;

namespace
{
    constexpr uint32_t kVisListIndexCompute = 3;

    // The per-frame block the base pass writes, so the software raster decodes the same view and names its ids with
    // the same list index the resolve will read them back through.
    nvrhi::BufferHandle WritePerFrameConstants(nvrhi::CommandListHandle commandList)
    {
        const nvrhi::BufferHandle perFrameCB = g_Renderer.m_RHI->m_NvrhiDevice->createBuffer(
            nvrhi::utils::CreateVolatileConstantBufferDesc((uint32_t)sizeof(srrhi::BasePassConstants), "ComputeRasterCB", 1));

        srrhi::BasePassConstants cb{};
        cb.SetView(g_Renderer.m_Scene.m_View);
        cb.SetPrevView(g_Renderer.m_Scene.m_ViewPrev);
        cb.SetDebugMode(uint32_t(Config::Get().m_DebugMode));
        cb.SetForcedTextureMip(g_Renderer.m_ForcedTextureMip);
        cb.SetWidth(g_Renderer.m_RHI->m_SwapchainExtent.x);
        cb.SetHeight(g_Renderer.m_RHI->m_SwapchainExtent.y);
        cb.SetVisListIndex(kVisListIndexCompute);
        commandList->writeBuffer(perFrameCB, &cb, sizeof(cb), 0);
        return perFrameCB;
    }

    // The base pass' binding set with the compute bucket's job list in the job slot. Everything the decode does not
    // read is a placeholder, exactly as in the resolve.
    srrhi::BasePassInputs MakeGeometryInputs(nvrhi::BufferHandle perFrameCB, nvrhi::BufferHandle clusterJobs)
    {
        const CommonResources& common = CommonResources::GetInstance();
        const Scene& scene = g_Renderer.m_Scene;

        srrhi::BasePassInputs inputs;
        inputs.SetPerFrameCB(perFrameCB);
        inputs.SetInstances(scene.m_InstanceDataBuffer);
        inputs.SetMaterials(scene.m_MaterialConstantsBuffer);
        inputs.SetVertices(scene.m_VertexBufferQuantized);
        inputs.SetMeshData(scene.m_MeshDataBuffer);
        inputs.SetHZB(common.DefaultTextureBlack);
        inputs.SetSceneAS(scene.m_TLAS);
        inputs.SetIndices(scene.m_IndexBuffer);
        inputs.SetOpaqueColor(common.DefaultTextureBlack);
        inputs.SetLights(scene.m_LightBuffer);
        inputs.SetClusterJobs(clusterJobs);
        inputs.SetClusterRecords(scene.m_ClusterRecordBuffer);
        inputs.SetClusterStreamData(g_Renderer.m_GeometryStreaming->GetStreamDataBuffer());
        inputs.SetClusterGroups(scene.m_ClusterGroupBuffer);
        inputs.SetClusterGroupStates(g_Renderer.m_GeometryStreaming->GetGroupStateBuffer());
        inputs.SetClusterJobsSecond(common.GetDummyStructuredSRV(sizeof(srrhi::ClusterJob)));
        inputs.SetClusterJobsMasked(common.GetDummyStructuredSRV(sizeof(srrhi::ClusterJob)));
        // OIT gather UAVs are placeholders here: this pass does not touch them.
        inputs.SetOitHead(CommonResources::GetInstance().GetDummyStructuredUAV(sizeof(uint32_t)));
        inputs.SetOitNodes(CommonResources::GetInstance().GetDummyStructuredUAV(sizeof(srrhi::OitNode)));
        inputs.SetOitCounter(CommonResources::GetInstance().GetDummyStructuredUAV(sizeof(uint32_t)));
        inputs.SetOcclusionDepth(CommonResources::GetInstance().DefaultTextureBlack);
        return inputs;
    }
}

// The dispatch: one thread group per cluster the cull routed here, each walking its cluster's triangles and keeping
// the nearest sample per pixel. The grid is the traversal's own argument slot, so nothing about the count reaches
// the CPU.
class ComputeRasterRenderer : public IRenderer
{
public:
    bool Setup(RenderGraph& renderGraph) override
    {
        if (!g_Renderer.IsComputeRasterActive())
            return false;

        renderGraph.ReadBuffer(g_RG_VisClusterJobLists[kVisListIndexCompute]);
        renderGraph.ReadBuffer(g_RG_ClusterIndirectArgs);

        const uint32_t width = g_Renderer.m_RHI->m_SwapchainExtent.x;
        const uint32_t height = g_Renderer.m_RHI->m_SwapchainExtent.y;

        RGBufferDesc coverage;
        coverage.m_NvrhiDesc.setByteSize(uint64_t(width) * height * sizeof(uint64_t))
            .setStructStride(sizeof(uint64_t))
            .setCanHaveUAVs(true)
            .setInitialState(nvrhi::ResourceStates::UnorderedAccess)
            .setKeepInitialState(true)
            .setDebugName("ComputeRasterCoverage_RG");
        renderGraph.DeclareBuffer(coverage, g_RG_ComputeRasterCoverage);
        return true;
    }

    void Render(nvrhi::CommandListHandle commandList, const RenderGraph& renderGraph) override
    {
        PROFILE_GPU_SCOPED("Compute Raster", commandList);

        const nvrhi::BufferHandle clusterJobs = renderGraph.GetBuffer(g_RG_VisClusterJobLists[kVisListIndexCompute],
                                                                     RGResourceAccessMode::Read);
        const nvrhi::BufferHandle indirectArgs = renderGraph.GetBuffer(g_RG_ClusterIndirectArgs, RGResourceAccessMode::Read);
        const nvrhi::BufferHandle coverage = renderGraph.GetBuffer(g_RG_ComputeRasterCoverage, RGResourceAccessMode::Write);

        // Zero means "this pixel was not compute-rasterised", so no key from last frame may survive.
        commandList->clearBufferUInt(coverage, 0);

        const nvrhi::BufferHandle perFrameCB = WritePerFrameConstants(commandList);
        srrhi::BasePassInputs inputs = MakeGeometryInputs(perFrameCB, clusterJobs);

        srrhi::ClusterComputeRasterInputs rasterInputs;
        rasterInputs.SetCoverage(coverage);

        Renderer::RenderPassParams params{
            .commandList = commandList,
            .shaderID = ShaderID::CLUSTERCOMPUTERASTER_CSMAIN,
            .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
            .dispatchParams = Renderer::ComputeDispatchParams{
                .indirectBuffer = indirectArgs,
                .indirectOffsetBytes = kClusterIndirectSlotComputeRaster * uint32_t(sizeof(srrhi::DispatchIndirectArguments))
            }
        };
        params.additionalBindingSets.push_back({ Renderer::CreateBindingSetDesc(rasterInputs), 1 });

        g_Renderer.AddComputePass(params);
    }

    const char* GetName() const override { return "Compute Raster"; }
};

// The replay: one fragment per pixel, handing the nearest compute-rasterised sample to the hardware depth test.
// The hardware decides the final order against everything the mesh shader drew, and the pixel shader writes the
// id, so the resolve cannot tell the two rasterisers apart.
class ComputeReplayRenderer : public IRenderer
{
public:
    bool Setup(RenderGraph& renderGraph) override
    {
        if (!g_Renderer.IsComputeRasterActive())
            return false;

        renderGraph.ReadBuffer(g_RG_ComputeRasterCoverage);
        renderGraph.ReadTexture(g_RG_DepthTexture);
        renderGraph.WriteTexture(g_RG_DepthTexture);
        renderGraph.WriteTexture(g_RG_VisibilityBuffer);
        return true;
    }

    void Render(nvrhi::CommandListHandle commandList, const RenderGraph& renderGraph) override
    {
        PROFILE_GPU_SCOPED("Compute Replay", commandList);

        const nvrhi::BufferHandle coverage = renderGraph.GetBuffer(g_RG_ComputeRasterCoverage, RGResourceAccessMode::Read);
        const nvrhi::TextureHandle visibility = renderGraph.GetTexture(g_RG_VisibilityBuffer, RGResourceAccessMode::Write);
        const nvrhi::TextureHandle depth = renderGraph.GetTexture(g_RG_DepthTexture, RGResourceAccessMode::Write);

        nvrhi::FramebufferDesc fbDesc;
        fbDesc.addColorAttachment(visibility);
        fbDesc.setDepthAttachment(depth);
        const nvrhi::FramebufferHandle framebuffer = g_Renderer.m_RHI->m_NvrhiDevice->createFramebuffer(fbDesc);

        srrhi::ComputeRasterReplayInputs inputs;
        inputs.m_Constants.SetWidth(g_Renderer.m_RHI->m_SwapchainExtent.x);
        inputs.m_Constants.SetHeight(g_Renderer.m_RHI->m_SwapchainExtent.y);
        inputs.SetCoverage(coverage);

        // The base pass' own depth state for opaque geometry, so a replayed pixel leaves the stencil coverage mask
        // and the depth buffer exactly as a rasterised fragment would have.
        nvrhi::DepthStencilState depthStencilState = CommonResources::GetInstance().DepthReadWrite;
        depthStencilState.stencilEnable = true;
        depthStencilState.frontFaceStencil.passOp = nvrhi::StencilOp::Replace;
        depthStencilState.frontFaceStencil.stencilFunc = nvrhi::ComparisonFunc::Always;
        depthStencilState.backFaceStencil = depthStencilState.frontFaceStencil;
        depthStencilState.stencilRefValue = 1;

        nvrhi::BlendState::RenderTarget blendState = CommonResources::GetInstance().BlendTargetOpaque;

        Renderer::RenderPassParams params{
            .commandList = commandList,
            .shaderID = ShaderID::COMPUTERASTERREPLAY_PSMAIN,
            .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
            .pushConstants = &inputs.m_Constants,
            .pushConstantsSize = srrhi::ComputeRasterReplayInputs::PushConstantBytes,
            .bIncludeBindlessResources = false,
            .framebuffer = framebuffer,
            .depthStencilState = &depthStencilState,
            .blendState = &blendState
        };

        g_Renderer.AddFullScreenPass(params);
    }

    const char* GetName() const override { return "Compute Replay"; }
};

REGISTER_RENDERER(ComputeRasterRenderer);
REGISTER_RENDERER(ComputeReplayRenderer);
