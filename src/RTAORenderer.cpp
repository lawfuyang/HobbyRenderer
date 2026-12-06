#include "Renderer.h"
#include "CommonResources.h"
#include "Config.h"
#include "Utilities.h"

#include "shaders/srrhi/cpp/RTAO.h"

// Cross-renderer handles: written here and read by DeferredRenderer and RTXDIRenderer.
RGTextureHandle g_RG_RTAOOutput;
RGTextureHandle g_RG_RTAODebug;

extern RGTextureHandle g_RG_DepthTexture;
extern RGTextureHandle g_RG_GBufferAlbedo;
extern RGTextureHandle g_RG_GBufferNormals;
extern RGTextureHandle g_RG_GBufferMotionVectors;

namespace
{
constexpr float kRTAORayBias          = 1.0e-3f;
constexpr float kRTAOMinAmbient       = 0.07f;
constexpr float kRTAOFalloffDecay     = 2.0f;
constexpr float kRTAODiffuseScale     = 0.5f;
constexpr float kRTAOStdDevGamma      = 0.6f;
constexpr float kRTAOMinStdDev        = 0.05f;
constexpr float kRTAODepthSigma       = 1.0f;
constexpr float kRTAONormalSigma      = 64.0f;
constexpr float kRTAOLuminanceSigma   = 1.0f;
constexpr float kRTAOSpatialSigma     = 1.5f;
constexpr float kRTAODisocclusionDecay = 1.0f;
constexpr float kRTAOOcclusionCutoff  = 0.4f;

// Full artistic ray length -> the distance actually traced, from the occlusion cutoff.
float TracedRayLength(float maxTheoretical, float decay)
{
    if (decay <= 0.0f)
        return maxTheoretical;

    const float t = sqrt(log(kRTAOOcclusionCutoff) / -decay);
    return std::max(maxTheoretical * t, 1.0f);
}
}

class RTAORenderer : public IRenderer
{
public:
    void PostSceneLoad() override
    {
        m_bHistoryValid = false;
    }

    bool Setup(RenderGraph& renderGraph) override
    {
        if (!g_Renderer.IsRTAOUsed())
        {
            m_bHistoryValid = false;
            // The deferred pass reads this handle whenever the RTAO view is current, so it must not stay valid
            // across a frame in which the pass did not declare the texture.
            g_RG_RTAODebug.Invalidate();
            return false;
        }

        const Config& cfg = Config::Get();
        m_Scale  = (cfg.m_RTAOResScale == 2 || cfg.m_RTAOResScale == 4) ? cfg.m_RTAOResScale : 1;
        m_bDenoise = cfg.m_bRTAODenoise;
        m_SpatialIterations = static_cast<uint32_t>(std::min(std::max(cfg.m_RTAOSpatialIterations, 0), 5));

        const uint32_t width  = g_Renderer.m_RHI->m_SwapchainExtent.x;
        const uint32_t height = g_Renderer.m_RHI->m_SwapchainExtent.y;
        m_Width  = width;
        m_Height = height;
        m_AOWidth  = std::max(1u, (width  + m_Scale - 1u) / m_Scale);
        m_AOHeight = std::max(1u, (height + m_Scale - 1u) / m_Scale);

        if (m_Width != m_LastWidth || m_Height != m_LastHeight || m_Scale != m_LastScale)
        {
            m_bHistoryValid = false;
            m_LastWidth = m_Width;
            m_LastHeight = m_Height;
            m_LastScale = m_Scale;
        }

        if (m_bClearOnNextRender)
        {
            m_bHistoryValid = false;
            m_bClearOnNextRender = false;
        }

        auto declarePersistent = [&](const char* name, nvrhi::Format format, RGTextureHandle& handle) -> bool
        {
            RGTextureDesc desc;
            desc.m_NvrhiDesc.width = m_AOWidth;
            desc.m_NvrhiDesc.height = m_AOHeight;
            desc.m_NvrhiDesc.format = format;
            desc.m_NvrhiDesc.isUAV = true;
            desc.m_NvrhiDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
            desc.m_NvrhiDesc.debugName = name;
            return renderGraph.DeclarePersistentTexture(desc, handle);
        };

        bool bAnyNew = false;
        bAnyNew = declarePersistent("RTAO_AO0", nvrhi::Format::R16_FLOAT, m_RG_AOColor[0]) || bAnyNew;
        bAnyNew = declarePersistent("RTAO_AO1", nvrhi::Format::R16_FLOAT, m_RG_AOColor[1]) || bAnyNew;
        bAnyNew = declarePersistent("RTAO_Moment0", nvrhi::Format::R16_FLOAT, m_RG_AOMoment[0]) || bAnyNew;
        bAnyNew = declarePersistent("RTAO_Moment1", nvrhi::Format::R16_FLOAT, m_RG_AOMoment[1]) || bAnyNew;
        bAnyNew = declarePersistent("RTAO_Tspp0", nvrhi::Format::R8_UINT, m_RG_AOTspp[0]) || bAnyNew;
        bAnyNew = declarePersistent("RTAO_Tspp1", nvrhi::Format::R8_UINT, m_RG_AOTspp[1]) || bAnyNew;
        bAnyNew = declarePersistent("RTAO_Normal0", nvrhi::Format::R32_UINT, m_RG_Normal[0]) || bAnyNew;
        bAnyNew = declarePersistent("RTAO_Normal1", nvrhi::Format::R32_UINT, m_RG_Normal[1]) || bAnyNew;
        bAnyNew = declarePersistent("RTAO_Depth0", nvrhi::Format::R16_FLOAT, m_RG_Depth[0]) || bAnyNew;
        bAnyNew = declarePersistent("RTAO_Depth1", nvrhi::Format::R16_FLOAT, m_RG_Depth[1]) || bAnyNew;

        if (bAnyNew)
            m_bHistoryValid = false;

        auto declareTransient = [&](const char* name, nvrhi::Format format, uint32_t w, uint32_t h, RGTextureHandle& handle)
        {
            RGTextureDesc desc;
            desc.m_NvrhiDesc.width = w;
            desc.m_NvrhiDesc.height = h;
            desc.m_NvrhiDesc.format = format;
            desc.m_NvrhiDesc.isUAV = true;
            desc.m_NvrhiDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
            desc.m_NvrhiDesc.debugName = name;
            renderGraph.DeclareTexture(desc, handle);
        };

        declareTransient("RTAO_Raw", nvrhi::Format::R16_FLOAT, m_AOWidth, m_AOHeight, m_RG_Raw);
        declareTransient("RTAO_HitDistance", nvrhi::Format::R16_FLOAT, m_AOWidth, m_AOHeight, m_RG_HitDistance);
        declareTransient("RTAO_LinearDepth", nvrhi::Format::R16_FLOAT, m_AOWidth, m_AOHeight, m_RG_LinearDepth);
        declareTransient("RTAO_ReprojectedAO", nvrhi::Format::R16_FLOAT, m_AOWidth, m_AOHeight, m_RG_ReprojectedAO);
        declareTransient("RTAO_ReprojectedMoment", nvrhi::Format::R16_FLOAT, m_AOWidth, m_AOHeight, m_RG_ReprojectedMoment);
        declareTransient("RTAO_ReprojectedTspp", nvrhi::Format::R8_UINT, m_AOWidth, m_AOHeight, m_RG_ReprojectedTspp);
        declareTransient("RTAO_Validity", nvrhi::Format::R8_UNORM, m_AOWidth, m_AOHeight, m_RG_Validity);
        declareTransient("RTAO_Variance", nvrhi::Format::R16_FLOAT, m_AOWidth, m_AOHeight, m_RG_Variance);
        declareTransient("RTAO_Temporal", nvrhi::Format::R16_FLOAT, m_AOWidth, m_AOHeight, m_RG_Temporal);
        declareTransient("RTAO_FilterA", nvrhi::Format::R16_FLOAT, m_AOWidth, m_AOHeight, m_RG_Filter[0]);
        declareTransient("RTAO_FilterB", nvrhi::Format::R16_FLOAT, m_AOWidth, m_AOHeight, m_RG_Filter[1]);

        m_RG_OutputTarget.Invalidate();
        if (m_Scale != 1)
            declareTransient("RTAO_Output", nvrhi::Format::R16_FLOAT, m_Width, m_Height, m_RG_OutputTarget);

        g_RG_RTAODebug.Invalidate();
        if (Config::Get().m_DebugMode == static_cast<int>(srrhi::CommonConsts::DEBUG_MODE_RTAO))
            declareTransient("RTAO_Debug", nvrhi::Format::RGBA16_FLOAT, m_Width, m_Height, g_RG_RTAODebug);

        const uint32_t curr = g_Renderer.m_FrameNumber & 1u;
        const uint32_t prev = curr ^ 1u;

        if (m_Scale == 1)
            g_RG_RTAOOutput = m_bDenoise ? m_RG_AOColor[curr] : m_RG_Raw;
        else
            g_RG_RTAOOutput = m_RG_OutputTarget;

        renderGraph.ReadTexture(g_RG_DepthTexture);
        renderGraph.ReadTexture(g_RG_GBufferNormals);
        renderGraph.ReadTexture(g_RG_GBufferAlbedo);
        renderGraph.ReadTexture(g_RG_GBufferMotionVectors);

        renderGraph.WriteTexture(m_RG_Raw);
        renderGraph.WriteTexture(m_RG_HitDistance);
        renderGraph.WriteTexture(m_RG_LinearDepth);
        renderGraph.WriteTexture(m_RG_Normal[curr]);
        renderGraph.WriteTexture(m_RG_Depth[curr]);

        renderGraph.ReadTexture(m_RG_AOColor[prev]);
        renderGraph.ReadTexture(m_RG_AOMoment[prev]);
        renderGraph.ReadTexture(m_RG_AOTspp[prev]);
        renderGraph.ReadTexture(m_RG_Normal[prev]);
        renderGraph.ReadTexture(m_RG_Depth[prev]);
        renderGraph.WriteTexture(m_RG_AOColor[curr]);
        renderGraph.WriteTexture(m_RG_AOMoment[curr]);
        renderGraph.WriteTexture(m_RG_AOTspp[curr]);
        // The upsampler reads the final full-resolution source out of the current AO history slot.
        renderGraph.ReadTexture(m_RG_AOColor[curr]);

        renderGraph.WriteTexture(m_RG_ReprojectedAO);
        renderGraph.WriteTexture(m_RG_ReprojectedMoment);
        renderGraph.WriteTexture(m_RG_ReprojectedTspp);
        renderGraph.WriteTexture(m_RG_Validity);
        renderGraph.WriteTexture(m_RG_Variance);
        renderGraph.WriteTexture(m_RG_Temporal);
        renderGraph.WriteTexture(m_RG_Filter[0]);
        renderGraph.WriteTexture(m_RG_Filter[1]);

        renderGraph.ReadTexture(m_RG_Raw);
        renderGraph.ReadTexture(m_RG_HitDistance);
        renderGraph.ReadTexture(m_RG_LinearDepth);
        renderGraph.ReadTexture(m_RG_Normal[curr]);
        renderGraph.ReadTexture(m_RG_Depth[curr]);
        renderGraph.ReadTexture(m_RG_AOTspp[curr]);
        renderGraph.ReadTexture(m_RG_ReprojectedAO);
        renderGraph.ReadTexture(m_RG_ReprojectedMoment);
        renderGraph.ReadTexture(m_RG_ReprojectedTspp);
        renderGraph.ReadTexture(m_RG_Validity);
        renderGraph.ReadTexture(m_RG_Variance);
        renderGraph.ReadTexture(m_RG_Temporal);
        renderGraph.ReadTexture(m_RG_Filter[0]);
        renderGraph.ReadTexture(m_RG_Filter[1]);

        if (m_RG_OutputTarget.IsValid())
            renderGraph.WriteTexture(m_RG_OutputTarget);

        if (g_RG_RTAODebug.IsValid())
            renderGraph.WriteTexture(g_RG_RTAODebug);

        return true;
    }

    void Render(nvrhi::CommandListHandle commandList, const RenderGraph& renderGraph) override
    {
        PROFILE_FUNCTION();

        nvrhi::DeviceHandle device = g_Renderer.m_RHI->m_NvrhiDevice;
        const uint32_t curr = g_Renderer.m_FrameNumber & 1u;
        const uint32_t prev = curr ^ 1u;

        const Config& cfg = Config::Get();
        const uint32_t maxTspp = static_cast<uint32_t>(std::max(cfg.m_RTAOMaxTspp, 1));
        const float maxTheoretical = std::max(cfg.m_RTAORayLength, 1.0f);
        const float rayLength = TracedRayLength(maxTheoretical, kRTAOFalloffDecay);

        srrhi::RTAOConstants constants;
        constants.SetView(g_Renderer.m_Scene.m_View);
        const Vector3 camPos = g_Renderer.m_Scene.m_Camera.GetPosition();
        constants.SetCameraPos(Vector4{ camPos.x, camPos.y, camPos.z, 1.0f });
        constants.SetRenderSize(Vector2U{ m_AOWidth, m_AOHeight });
        constants.SetDisplaySize(Vector2U{ m_Width, m_Height });
        constants.SetFrameIndex(g_Renderer.m_FrameNumber);
        constants.SetScale(m_Scale);
        constants.SetSpp(static_cast<uint32_t>(std::max(cfg.m_RTAOSpp, 1)));
        constants.SetCbCheckerboard(cfg.m_bRTAOCheckerboard ? 1u : 0u);
        constants.SetCbDenoise(m_bDenoise ? 1u : 0u);
        constants.SetCbQuality(cfg.m_bRTAOQuality ? 1u : 0u);
        constants.SetMaxTspp(maxTspp);
        constants.SetHistoryValid(m_bHistoryValid ? 1u : 0u);
        constants.SetSpatialIterations(m_SpatialIterations);
        constants.SetDebugView(static_cast<uint32_t>(std::min(std::max(cfg.m_RTAODebugView, 0), 9)));
        constants.SetRayLength(rayLength);
        constants.SetMaxTheoreticalRayLength(maxTheoretical);
        constants.SetRayBias(kRTAORayBias);
        constants.SetMinAmbient(kRTAOMinAmbient);
        constants.SetFalloffDecay(kRTAOFalloffDecay);
        constants.SetDiffuseReflectanceScale(kRTAODiffuseScale);
        constants.SetTemporalAlphaMin(1.0f / float(maxTspp));
        constants.SetStdDevGamma(kRTAOStdDevGamma);
        constants.SetMinStdDev(kRTAOMinStdDev);
        constants.SetDepthSigma(kRTAODepthSigma);
        constants.SetNormalSigma(kRTAONormalSigma);
        constants.SetLuminanceSigma(kRTAOLuminanceSigma);
        constants.SetSpatialSigma(kRTAOSpatialSigma);
        constants.SetDisocclusionDecay(kRTAODisocclusionDecay);
        constants.SetApproximateInterreflections(1u);

        const nvrhi::BufferDesc cbDesc =
            nvrhi::utils::CreateVolatileConstantBufferDesc(sizeof(srrhi::RTAOConstants), "RTAOConstants", 1);
        const nvrhi::BufferHandle constantBuffer = device->createBuffer(cbDesc);
        commandList->writeBuffer(constantBuffer, &constants, sizeof(constants), 0);

        nvrhi::TextureHandle depth = renderGraph.GetTexture(g_RG_DepthTexture, RGResourceAccessMode::Read);
        nvrhi::TextureHandle normals = renderGraph.GetTexture(g_RG_GBufferNormals, RGResourceAccessMode::Read);
        nvrhi::TextureHandle albedo = renderGraph.GetTexture(g_RG_GBufferAlbedo, RGResourceAccessMode::Read);
        nvrhi::TextureHandle motion = renderGraph.GetTexture(g_RG_GBufferMotionVectors, RGResourceAccessMode::Read);

        nvrhi::TextureHandle raw = renderGraph.GetTexture(m_RG_Raw, RGResourceAccessMode::Write);
        nvrhi::TextureHandle hitDistance = renderGraph.GetTexture(m_RG_HitDistance, RGResourceAccessMode::Write);
        nvrhi::TextureHandle linearDepth = renderGraph.GetTexture(m_RG_LinearDepth, RGResourceAccessMode::Write);
        nvrhi::TextureHandle currentNormal = renderGraph.GetTexture(m_RG_Normal[curr], RGResourceAccessMode::Write);
        nvrhi::TextureHandle currentDepth = renderGraph.GetTexture(m_RG_Depth[curr], RGResourceAccessMode::Write);

        nvrhi::TextureHandle historyAO = renderGraph.GetTexture(m_RG_AOColor[prev], RGResourceAccessMode::Read);
        nvrhi::TextureHandle historyMoment = renderGraph.GetTexture(m_RG_AOMoment[prev], RGResourceAccessMode::Read);
        nvrhi::TextureHandle historyTspp = renderGraph.GetTexture(m_RG_AOTspp[prev], RGResourceAccessMode::Read);
        nvrhi::TextureHandle historyNormal = renderGraph.GetTexture(m_RG_Normal[prev], RGResourceAccessMode::Read);
        nvrhi::TextureHandle historyDepth = renderGraph.GetTexture(m_RG_Depth[prev], RGResourceAccessMode::Read);

        nvrhi::TextureHandle reprojectedAO = renderGraph.GetTexture(m_RG_ReprojectedAO, RGResourceAccessMode::Write);
        nvrhi::TextureHandle reprojectedMoment = renderGraph.GetTexture(m_RG_ReprojectedMoment, RGResourceAccessMode::Write);
        nvrhi::TextureHandle reprojectedTspp = renderGraph.GetTexture(m_RG_ReprojectedTspp, RGResourceAccessMode::Write);
        nvrhi::TextureHandle validity = renderGraph.GetTexture(m_RG_Validity, RGResourceAccessMode::Write);
        nvrhi::TextureHandle variance = renderGraph.GetTexture(m_RG_Variance, RGResourceAccessMode::Write);
        nvrhi::TextureHandle temporal = renderGraph.GetTexture(m_RG_Temporal, RGResourceAccessMode::Write);

        nvrhi::TextureHandle filtered[2] = {
            renderGraph.GetTexture(m_RG_Filter[0], RGResourceAccessMode::Write),
            renderGraph.GetTexture(m_RG_Filter[1], RGResourceAccessMode::Write)
        };

        nvrhi::TextureHandle historyAOOut = renderGraph.GetTexture(m_RG_AOColor[curr], RGResourceAccessMode::Write);
        nvrhi::TextureHandle historyMomentOut = renderGraph.GetTexture(m_RG_AOMoment[curr], RGResourceAccessMode::Write);
        nvrhi::TextureHandle historyTsppOut = renderGraph.GetTexture(m_RG_AOTspp[curr], RGResourceAccessMode::Write);

        nvrhi::TextureHandle outputTarget = m_RG_OutputTarget.IsValid()
            ? renderGraph.GetTexture(m_RG_OutputTarget, RGResourceAccessMode::Write)
            : nullptr;

        // ---- Ray trace ----------------------------------------------------------
        {
            srrhi::RTAORayTraceInputs inputs;
            inputs.SetConst(constantBuffer);
            inputs.SetDepth(depth);
            inputs.SetNormals(normals);
            inputs.SetAlbedo(albedo);
            inputs.SetBlueNoise(CommonResources::GetInstance().BlueNoiseTexture);
            inputs.SetSceneAS(g_Renderer.m_Scene.m_TLAS);
            inputs.SetInstances(g_Renderer.m_Scene.m_InstanceDataBuffer);
            inputs.SetMeshData(g_Renderer.m_Scene.m_MeshDataBuffer);
            inputs.SetMaterials(g_Renderer.m_Scene.m_MaterialConstantsBuffer);
            inputs.SetIndices(g_Renderer.m_Scene.m_IndexBuffer);
            inputs.SetVertices(g_Renderer.m_Scene.m_VertexBufferQuantized);
            inputs.SetRawAO(raw, 0);
            inputs.SetHitDistance(hitDistance, 0);
            inputs.SetLinearDepth(linearDepth, 0);
            inputs.SetNormalHistory(currentNormal, 0);
            inputs.SetDepthHistory(currentDepth, 0);

            g_Renderer.AddComputePass({
                .commandList = commandList,
                .shaderID = ShaderID::RTAO_RTAORAYTRACE_CSMAIN,
                .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
                .dispatchParams = {
                    .x = DivideAndRoundUp(m_AOWidth, 8u),
                    .y = DivideAndRoundUp(m_AOHeight, 4u),
                    .z = 1u
                }
            });
        }

        if (!m_bDenoise)
        {
            if (outputTarget)
                AddUpsample(commandList, constantBuffer, raw, linearDepth, currentNormal, depth, normals, outputTarget);

            if (Config::Get().m_DebugMode == static_cast<int>(srrhi::CommonConsts::DEBUG_MODE_RTAO))
                AddDebug(commandList, constantBuffer, raw, raw, hitDistance, historyTsppOut, variance, normals, validity);

            m_bHistoryValid = false;
            return;
        }

        // ---- Temporal reprojection ---------------------------------------------
        {
            srrhi::RTAOTemporalInputs inputs;
            inputs.SetConst(constantBuffer);
            inputs.SetRawAO(raw);
            inputs.SetLinearDepth(linearDepth);
            inputs.SetCurrentNormal(currentNormal);
            inputs.SetMotion(motion);
            inputs.SetHistoryAO(historyAO);
            inputs.SetHistoryMoment(historyMoment);
            inputs.SetHistoryTspp(historyTspp);
            inputs.SetHistoryNormal(historyNormal);
            inputs.SetHistoryDepth(historyDepth);
            inputs.SetReprojectedAO(reprojectedAO, 0);
            inputs.SetReprojectedMoment(reprojectedMoment, 0);
            inputs.SetReprojectedTspp(reprojectedTspp, 0);
            inputs.SetValidity(validity, 0);

            g_Renderer.AddComputePass({
                .commandList = commandList,
                .shaderID = ShaderID::RTAO_RTAOTEMPORALREPROJECT_CSMAIN,
                .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
                .dispatchParams = {
                    .x = DivideAndRoundUp(m_AOWidth, 8u),
                    .y = DivideAndRoundUp(m_AOHeight, 8u),
                    .z = 1u
                }
            });
        }

        // ---- Variance -----------------------------------------------------------
        {
            srrhi::RTAOVarianceInputs inputs;
            inputs.SetConst(constantBuffer);
            inputs.SetRawAO(raw);
            inputs.SetLinearDepth(linearDepth);
            inputs.SetCurrentNormal(currentNormal);
            inputs.SetReprojectedAO(reprojectedAO);
            inputs.SetReprojectedMoment(reprojectedMoment);
            inputs.SetReprojectedTspp(reprojectedTspp);
            inputs.SetVariance(variance, 0);

            g_Renderer.AddComputePass({
                .commandList = commandList,
                .shaderID = ShaderID::RTAO_RTAOVARIANCE_CSMAIN,
                .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
                .dispatchParams = {
                    .x = DivideAndRoundUp(m_AOWidth, 8u),
                    .y = DivideAndRoundUp(m_AOHeight, 8u),
                    .z = 1u
                }
            });
        }

        // ---- Temporal blend -----------------------------------------------------
        const bool bSpatial = m_SpatialIterations > 0;
        nvrhi::TextureHandle temporalTarget = bSpatial ? temporal : historyAOOut;
        {
            srrhi::RTAOBlendInputs inputs;
            inputs.SetConst(constantBuffer);
            inputs.SetRawAO(raw);
            inputs.SetReprojectedAO(reprojectedAO);
            inputs.SetReprojectedMoment(reprojectedMoment);
            inputs.SetReprojectedTspp(reprojectedTspp);
            inputs.SetVariance(variance);
            inputs.SetTemporalAO(temporalTarget, 0);
            inputs.SetOutMoment(historyMomentOut, 0);
            inputs.SetOutTspp(historyTsppOut, 0);

            g_Renderer.AddComputePass({
                .commandList = commandList,
                .shaderID = ShaderID::RTAO_RTAOTEMPORALBLEND_CSMAIN,
                .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
                .dispatchParams = {
                    .x = DivideAndRoundUp(m_AOWidth, 8u),
                    .y = DivideAndRoundUp(m_AOHeight, 8u),
                    .z = 1u
                }
            });
        }

        // ---- A-trous spatial filter --------------------------------------------
        nvrhi::TextureHandle finalAO = historyAOOut;
        if (bSpatial)
        {
            nvrhi::TextureHandle source = temporal;
            for (uint32_t iteration = 0; iteration < m_SpatialIterations; ++iteration)
            {
                nvrhi::TextureHandle destination = filtered[iteration & 1u];

                srrhi::RTAOSpatialInputs inputs;
                inputs.SetConst(constantBuffer);
                inputs.SetInputAO(source);
                inputs.SetVariance(variance);
                inputs.SetLinearDepth(linearDepth);
                inputs.SetCurrentNormal(currentNormal);
                inputs.SetHitDistance(hitDistance);
                inputs.SetTspp(historyTsppOut);
                inputs.SetOutputAO(destination, 0);

                srrhi::RTAOSpatialPC pc{};
                pc.SetIteration(iteration);

                g_Renderer.AddComputePass({
                    .commandList = commandList,
                    .shaderID = ShaderID::RTAO_RTAOSPATIALFILTER_CSMAIN,
                    .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
                    .pushConstants = &pc,
                    .pushConstantsSize = srrhi::RTAOSpatialInputs::PushConstantBytes,
                    .dispatchParams = {
                        .x = DivideAndRoundUp(m_AOWidth, 8u),
                        .y = DivideAndRoundUp(m_AOHeight, 8u),
                        .z = 1u
                    }
                });

                source = destination;
            }

            // The last spatial result goes through the disocclusion blur, which writes the persistent history.
            srrhi::RTAODisocclusionInputs disocc;
            disocc.SetConst(constantBuffer);
            disocc.SetInputAO(source);
            disocc.SetLinearDepth(linearDepth);
            disocc.SetCurrentNormal(currentNormal);
            disocc.SetTspp(historyTsppOut);
            disocc.SetOutputAO(historyAOOut, 0);

            g_Renderer.AddComputePass({
                .commandList = commandList,
                .shaderID = ShaderID::RTAO_RTAODISOCCLUSIONBLUR_CSMAIN,
                .bindingSetDesc = Renderer::CreateBindingSetDesc(disocc),
                .dispatchParams = {
                    .x = DivideAndRoundUp(m_AOWidth, 8u),
                    .y = DivideAndRoundUp(m_AOHeight, 8u),
                    .z = 1u
                }
            });

            finalAO = historyAOOut;
        }

        // ---- Upsample -----------------------------------------------------------
        if (outputTarget)
            AddUpsample(commandList, constantBuffer, finalAO, linearDepth, currentNormal, depth, normals, outputTarget);

        // ---- Debug resolve ------------------------------------------------------
        if (Config::Get().m_DebugMode == static_cast<int>(srrhi::CommonConsts::DEBUG_MODE_RTAO))
            AddDebug(commandList, constantBuffer, raw, finalAO, hitDistance, historyTsppOut, variance, normals, validity);

        m_bHistoryValid = true;
    }

    const char* GetName() const override { return "RTAORenderer"; }

private:
    void AddUpsample(nvrhi::CommandListHandle commandList, nvrhi::BufferHandle constantBuffer,
                     nvrhi::TextureHandle coarseAO, nvrhi::TextureHandle coarseDepth,
                     nvrhi::TextureHandle coarseNormal, nvrhi::TextureHandle fullDepth,
                     nvrhi::TextureHandle fullNormals, nvrhi::TextureHandle output)
    {
        srrhi::RTAOUpsampleInputs inputs;
        inputs.SetConst(constantBuffer);
        inputs.SetCoarseAO(coarseAO);
        inputs.SetCoarseLinearDepth(coarseDepth);
        inputs.SetCoarseNormal(coarseNormal);
        inputs.SetFullDepth(fullDepth);
        inputs.SetFullNormals(fullNormals);
        inputs.SetOutputAO(output, 0);

        g_Renderer.AddComputePass({
            .commandList = commandList,
            .shaderID = ShaderID::RTAO_RTAOUPSAMPLE_CSMAIN,
            .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
            .dispatchParams = {
                .x = DivideAndRoundUp(m_Width, 8u),
                .y = DivideAndRoundUp(m_Height, 8u),
                .z = 1u
            }
        });
    }

    void AddDebug(nvrhi::CommandListHandle commandList, nvrhi::BufferHandle constantBuffer,
                  nvrhi::TextureHandle raw, nvrhi::TextureHandle denoised,
                  nvrhi::TextureHandle hitDistance, nvrhi::TextureHandle tspp,
                  nvrhi::TextureHandle variance, nvrhi::TextureHandle fullNormals,
                  nvrhi::TextureHandle validity)
    {
        if (!g_RG_RTAODebug.IsValid())
            return;

        const nvrhi::TextureHandle debugOutput = g_Renderer.m_RenderGraph.GetTexture(g_RG_RTAODebug, RGResourceAccessMode::Write);

        srrhi::RTAODebugInputs inputs;
        inputs.SetConst(constantBuffer);
        inputs.SetRawAO(raw);
        inputs.SetDenoisedAO(denoised);
        inputs.SetHitDistance(hitDistance);
        inputs.SetTspp(tspp);
        inputs.SetVariance(variance);
        inputs.SetFullNormals(fullNormals);
        inputs.SetValidity(validity);
        inputs.SetDebugOutput(debugOutput, 0);

        g_Renderer.AddComputePass({
            .commandList = commandList,
            .shaderID = ShaderID::RTAO_RTAODEBUGRESOLVE_CSMAIN,
            .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
            .dispatchParams = {
                .x = DivideAndRoundUp(m_Width, 8u),
                .y = DivideAndRoundUp(m_Height, 8u),
                .z = 1u
            }
        });
    }

    RGTextureHandle m_RG_AOColor[2];
    RGTextureHandle m_RG_AOMoment[2];
    RGTextureHandle m_RG_AOTspp[2];
    RGTextureHandle m_RG_Normal[2];
    RGTextureHandle m_RG_Depth[2];
    RGTextureHandle m_RG_Raw;
    RGTextureHandle m_RG_HitDistance;
    RGTextureHandle m_RG_LinearDepth;
    RGTextureHandle m_RG_ReprojectedAO;
    RGTextureHandle m_RG_ReprojectedMoment;
    RGTextureHandle m_RG_ReprojectedTspp;
    RGTextureHandle m_RG_Validity;
    RGTextureHandle m_RG_Variance;
    RGTextureHandle m_RG_Temporal;
    RGTextureHandle m_RG_Filter[2];
    RGTextureHandle m_RG_OutputTarget;

    bool     m_bHistoryValid = false;
    bool     m_bDenoise = true;
    uint32_t m_Scale = 1;
    uint32_t m_SpatialIterations = 3;
    uint32_t m_Width = 0;
    uint32_t m_Height = 0;
    uint32_t m_AOWidth = 0;
    uint32_t m_AOHeight = 0;
    uint32_t m_LastWidth = 0;
    uint32_t m_LastHeight = 0;
    uint32_t m_LastScale = 1;
};

REGISTER_RENDERER(RTAORenderer);
