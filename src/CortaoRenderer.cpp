#include "Renderer.h"
#include "CommonResources.h"
#include "Config.h"
#include "Utilities.h"
#include "TextureLoader.h"

#include "shaders/srrhi/cpp/Cortao.h"

// Cross-renderer handles: the RTAO slot is what the deferred and ReSTIR passes multiply into the
// indirect diffuse, so CORTAO writes the same handles. g_RG_RTAOOutput is owned by RTAORenderer.cpp.
extern RGTextureHandle g_RG_RTAOOutput;
extern RGTextureHandle g_RG_RTAODebug;

extern RGTextureHandle g_RG_DepthTexture;
extern RGTextureHandle g_RG_GBufferNormals;

namespace
{
// Reference defaults. The parameter structs are built in Render() from these plus the Config knobs.
constexpr uint32_t kCortaoMaxMips               = 8;
constexpr float    kCortaoMipBias               = -4.0f;
constexpr float    kCortaoMaxSlopeCompensation  = 4.0f;
constexpr float    kCortaoBackfaceThreshold     = 0.5f;
constexpr float    kCortaoBackfaceBoost         = 0.0f;
constexpr float    kCortaoFilterDepthSensitivity  = 512.0f;
constexpr float    kCortaoFilterNormalSensitivity = 128.0f;
constexpr uint32_t kCortaoFixedRandomSeed       = 0x9E3779B9u;

constexpr uint32_t kLutWidth  = 24;
constexpr uint32_t kLutHeight = 24;
constexpr uint32_t kLutDepth  = 16;

uint32_t ShaderIdForSampleCount(int sampleCount)
{
    switch (sampleCount)
    {
    case 4:  return ShaderID::CORTAOMAINPASS_CORTAOMAIN_CSMAIN_CORTAO_SAMPLE_COUNT_4;
    case 8:  return ShaderID::CORTAOMAINPASS_CORTAOMAIN_CSMAIN_CORTAO_SAMPLE_COUNT_8;
    case 32: return ShaderID::CORTAOMAINPASS_CORTAOMAIN_CSMAIN_CORTAO_SAMPLE_COUNT_32;
    default: return ShaderID::CORTAOMAINPASS_CORTAOMAIN_CSMAIN_CORTAO_SAMPLE_COUNT_16;
    }
}
}

// CORTAO: screen-space circular occluder ray-traced AO. Three compute passes (packed-data prepass,
// occluder main pass, sparse prefilter) over the G-buffer depth and world normals. No TLAS, no ray
// queries; see docs/cortao-implementation-plan.md for the coordinate-system adaptation.
class CortaoRenderer : public IRenderer
{
public:
    void Initialize() override
    {
        LoadOccluderLookup();
    }

    bool Setup(RenderGraph& renderGraph) override
    {
        if (!g_Renderer.IsCortaoUsed() || !m_OccluderLookup)
            return false;

        const Config& cfg = Config::Get();
        m_Width  = g_Renderer.m_RHI->m_SwapchainExtent.x;
        m_Height = g_Renderer.m_RHI->m_SwapchainExtent.y;
        m_bFilter = cfg.m_bCortaoFilter;
        m_SampleCount = cfg.m_CortaoSamples;

        const uint32_t extent = std::max(1u, std::max(m_Width, m_Height));
        const uint32_t maxMips = 1u + static_cast<uint32_t>(std::floor(std::log2(float(extent))));
        m_MipCount = std::min(kCortaoMaxMips, maxMips);

        auto declareTransient = [&](const char* name, nvrhi::Format format, uint32_t mipLevels, RGTextureHandle& handle)
        {
            RGTextureDesc desc;
            desc.m_NvrhiDesc.width = m_Width;
            desc.m_NvrhiDesc.height = m_Height;
            desc.m_NvrhiDesc.mipLevels = mipLevels;
            desc.m_NvrhiDesc.format = format;
            desc.m_NvrhiDesc.isUAV = true;
            desc.m_NvrhiDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
            desc.m_NvrhiDesc.debugName = name;
            renderGraph.DeclareTexture(desc, handle);
        };

        declareTransient("Cortao_Packed", nvrhi::Format::R32_UINT, m_MipCount, m_RG_Packed);
        declareTransient("Cortao_RawAO", nvrhi::Format::R8_UNORM, 1, m_RG_RawAO);
        if (m_bFilter)
            declareTransient("Cortao_FilteredAO", nvrhi::Format::R8_UNORM, 1, m_RG_FilteredAO);

        g_RG_RTAODebug.Invalidate();
        const bool bDebugView = Config::Get().m_DebugMode == static_cast<int>(srrhi::CommonConsts::DEBUG_MODE_RTAO);
        if (bDebugView)
        {
            RGTextureDesc desc;
            desc.m_NvrhiDesc.width = m_Width;
            desc.m_NvrhiDesc.height = m_Height;
            desc.m_NvrhiDesc.format = nvrhi::Format::RGBA16_FLOAT;
            desc.m_NvrhiDesc.isUAV = true;
            desc.m_NvrhiDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
            desc.m_NvrhiDesc.debugName = "Cortao_Debug";
            renderGraph.DeclareTexture(desc, g_RG_RTAODebug);
        }

        g_RG_RTAOOutput = m_bFilter ? m_RG_FilteredAO : m_RG_RawAO;

        renderGraph.ReadTexture(g_RG_DepthTexture);
        renderGraph.ReadTexture(g_RG_GBufferNormals);

        // Prepass writes every packed mip; main and filter read it back.
        renderGraph.WriteTexture(m_RG_Packed);
        renderGraph.WriteTexture(m_RG_RawAO);
        renderGraph.ReadTexture(m_RG_Packed);
        renderGraph.ReadTexture(m_RG_RawAO);

        if (m_bFilter)
        {
            renderGraph.ReadTexture(m_RG_Packed);
            renderGraph.WriteTexture(m_RG_FilteredAO);
        }

        if (g_RG_RTAODebug.IsValid())
        {
            renderGraph.ReadTexture(m_bFilter ? m_RG_FilteredAO : m_RG_RawAO);
            renderGraph.WriteTexture(g_RG_RTAODebug);
        }

        return true;
    }

    void Render(nvrhi::CommandListHandle commandList, const RenderGraph& renderGraph) override
    {
        PROFILE_FUNCTION();

        nvrhi::DeviceHandle device = g_Renderer.m_RHI->m_NvrhiDevice;
        const Config& cfg = Config::Get();
        const srrhi::PlanarViewConstants& view = g_Renderer.m_Scene.m_View;
        const float nearZ = g_Renderer.m_Scene.m_Camera.GetProjection().nearZ;

        // Rerandomise while a temporal filter consumes the result; hold the pattern still otherwise.
        const uint32_t randomSeed = g_Renderer.m_bTAAEnabled
            ? (g_Renderer.m_FrameNumber * 1664525u + 1013904223u)
            : kCortaoFixedRandomSeed;

        const uint32_t packedResolution = m_Width | (m_Height << 16u);
        const float ratio = std::clamp(cfg.m_CortaoScreenRadiusRatio, 0.01f, 0.5f);
        const float radius = std::max(cfg.m_CortaoRadius, 0.01f);

        // ---- Prepass parameters -------------------------------------------------
        srrhi::CortaoPrepassParams prepassParams;
        prepassParams.SetPackedResolution(packedResolution);
        // Reverse-depth infinite projection: depth = nearZ / viewZ, so 1/(depth * scale) = viewZ.
        prepassParams.SetDepthScale(1.0f / nearZ);
        prepassParams.SetDepthOffset(0.0f);
        prepassParams.SetRandomSeed(randomSeed);
        prepassParams.SetMipCount(m_MipCount);
        prepassParams.SetWorldToView(view.m_MatWorldToView);

        const nvrhi::BufferDesc prepassCbDesc =
            nvrhi::utils::CreateVolatileConstantBufferDesc(sizeof(prepassParams), "CortaoPrepassCB", 1);
        const nvrhi::BufferHandle prepassCb = device->createBuffer(prepassCbDesc);
        commandList->writeBuffer(prepassCb, &prepassParams, sizeof(prepassParams), 0);

        // ---- Main pass parameters -----------------------------------------------
        // Mirrors CORTAO::populateMainPassParameters with flipY = true against the unjittered
        // projection. The mirrored view space makes CORTAO's right-handed unprojection exact here.
        const Matrix& proj = view.m_MatViewToClipNoOffset;
        const Matrix& invProj = view.m_MatClipToViewNoOffset;
        const float projX = proj._11;
        const float projY = proj._22;
        const float projOffsetX = proj._31;
        const float projOffsetY = proj._32;
        const float invX = invProj._11;
        const float invY = invProj._22;
        const float invOffsetX = invProj._41;
        const float invOffsetY = invProj._42;

        const float maxApparentCircleRadius = invY * ratio * 2.0f;

        srrhi::CortaoMainPassParams mainParams;
        mainParams.SetPackedResolution(packedResolution);
        mainParams.SetRandomSeed(randomSeed);
        mainParams.SetNormalBias(invX / float(m_Width) * std::sqrt(2.0f));
        mainParams.SetRadius(radius);
        mainParams.SetUnprojectParams(Vector4{
            +2.0f * invX,
            -2.0f * invY,
            -invX + invOffsetX,
            +invY + invOffsetY });
        mainParams.SetProjectionParams(Vector4{
            +0.5f * projX,
            -0.5f * projY,
            -0.5f + 0.5f * projOffsetX,
            -0.5f - 0.5f * projOffsetY });
        mainParams.SetMaxApparentCircleRadiusCoefficient(
            maxApparentCircleRadius / std::sqrt(maxApparentCircleRadius * maxApparentCircleRadius + 1.0f));
        mainParams.SetMipBias(std::log2(projY * float(m_Height) * 0.5f) + kCortaoMipBias);
        mainParams.SetInverseMaxSlopeCompensation(1.0f / kCortaoMaxSlopeCompensation);
        mainParams.SetBackfaceThreshold(kCortaoBackfaceThreshold);
        mainParams.SetBackfaceBoost(kCortaoBackfaceBoost);
        mainParams.SetWorldToView(view.m_MatWorldToView);

        const nvrhi::BufferDesc mainCbDesc =
            nvrhi::utils::CreateVolatileConstantBufferDesc(sizeof(mainParams), "CortaoMainCB", 1);
        const nvrhi::BufferHandle mainCb = device->createBuffer(mainCbDesc);
        commandList->writeBuffer(mainCb, &mainParams, sizeof(mainParams), 0);

        // ---- Filter parameters ---------------------------------------------------
        srrhi::CortaoFilterPassParams filterParams;
        filterParams.SetPackedResolution(packedResolution);
        filterParams.SetDepthSensitivity(kCortaoFilterDepthSensitivity);
        filterParams.SetNormalSensitivity(kCortaoFilterNormalSensitivity);

        const nvrhi::BufferDesc filterCbDesc =
            nvrhi::utils::CreateVolatileConstantBufferDesc(sizeof(filterParams), "CortaoFilterCB", 1);
        const nvrhi::BufferHandle filterCb = device->createBuffer(filterCbDesc);
        commandList->writeBuffer(filterCb, &filterParams, sizeof(filterParams), 0);

        // ---- Resources ------------------------------------------------------------
        nvrhi::TextureHandle depth = renderGraph.GetTexture(g_RG_DepthTexture, RGResourceAccessMode::Read);
        nvrhi::TextureHandle normals = renderGraph.GetTexture(g_RG_GBufferNormals, RGResourceAccessMode::Read);
        nvrhi::TextureHandle packed = renderGraph.GetTexture(m_RG_Packed, RGResourceAccessMode::Write);
        nvrhi::TextureHandle rawAO = renderGraph.GetTexture(m_RG_RawAO, RGResourceAccessMode::Write);
        nvrhi::TextureHandle filteredAO = m_bFilter
            ? renderGraph.GetTexture(m_RG_FilteredAO, RGResourceAccessMode::Write)
            : nullptr;

        // The main pass returns early on sky pixels (depth 0) and the filter only writes covered pixels,
        // so without a clear their AO would be undefined memory. 1.0 is the physically correct value there
        // and it makes the Debug Mode 14 view well defined.
        commandList->clearTextureFloat(rawAO, nvrhi::AllSubresources, nvrhi::Color(1.0f));
        if (filteredAO)
            commandList->clearTextureFloat(filteredAO, nvrhi::AllSubresources, nvrhi::Color(1.0f));

        // ---- Prepass --------------------------------------------------------------
        {
            srrhi::CortaoPrepassInputs inputs;
            inputs.SetConst(prepassCb);
            inputs.SetDepth(depth);
            inputs.SetNormals(normals);

            // Every mip needs its own UAV binding; mips beyond the chain reuse the last valid one and
            // are never written (the shader stops at mipCount).
            inputs.SetPackedMip0(packed, std::min(0, int(m_MipCount) - 1));
            inputs.SetPackedMip1(packed, std::min(1, int(m_MipCount) - 1));
            inputs.SetPackedMip2(packed, std::min(2, int(m_MipCount) - 1));
            inputs.SetPackedMip3(packed, std::min(3, int(m_MipCount) - 1));
            inputs.SetPackedMip4(packed, std::min(4, int(m_MipCount) - 1));
            inputs.SetPackedMip5(packed, std::min(5, int(m_MipCount) - 1));
            inputs.SetPackedMip6(packed, std::min(6, int(m_MipCount) - 1));
            inputs.SetPackedMip7(packed, std::min(7, int(m_MipCount) - 1));

            g_Renderer.AddComputePass({
                .commandList = commandList,
                .shaderID = ShaderID::CORTAOPREPASS_CORTAOPREPASS_CSMAIN,
                .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
                .dispatchParams = {
                    .x = DivideAndRoundUp(m_Width, 8u),
                    .y = DivideAndRoundUp(m_Height, 8u),
                    .z = 1u
                }
            });
        }

        // ---- Main pass ------------------------------------------------------------
        {
            srrhi::CortaoMainPassInputs inputs;
            inputs.SetConst(mainCb);
            inputs.SetPackedData(packed);
            inputs.SetNormals(normals);
            inputs.SetOccluderLookup(m_OccluderLookup);
            inputs.SetBorderSampler(CommonResources::GetInstance().PointClampBorderBlack);
            inputs.SetClampSampler(CommonResources::GetInstance().PointClamp);
            inputs.SetOutput(rawAO, 0);

            g_Renderer.AddComputePass({
                .commandList = commandList,
                .shaderID = ShaderIdForSampleCount(m_SampleCount),
                .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
                .dispatchParams = {
                    .x = DivideAndRoundUp(m_Width, 16u),
                    .y = DivideAndRoundUp(m_Height, 16u),
                    .z = 1u
                }
            });
        }

        // ---- Filter ---------------------------------------------------------------
        if (m_bFilter)
        {
            srrhi::CortaoFilterPassInputs inputs;
            inputs.SetConst(filterCb);
            inputs.SetPackedData(packed);
            inputs.SetSSAO(rawAO);
            inputs.SetBorderSampler(CommonResources::GetInstance().PointClampBorderBlack);
            inputs.SetFilterOutput(filteredAO, 0);

            g_Renderer.AddComputePass({
                .commandList = commandList,
                .shaderID = ShaderID::CORTAOFILTERPASS_CORTAOFILTER_CSMAIN,
                .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
                .dispatchParams = {
                    .x = DivideAndRoundUp(m_Width, 16u),
                    .y = DivideAndRoundUp(m_Height, 16u),
                    .z = 1u
                }
            });
        }

        // ---- Debug Mode 14 resolve -----------------------------------------------
        if (g_RG_RTAODebug.IsValid())
        {
            // The RTAO panel's sub-view 2 is the raw estimate; everything else shows the final AO.
            const bool bWantRaw = Config::Get().m_RTAODebugView == 2;
            nvrhi::TextureHandle debugSource = (bWantRaw || !m_bFilter) ? rawAO : filteredAO;
            nvrhi::TextureHandle debugTarget = renderGraph.GetTexture(g_RG_RTAODebug, RGResourceAccessMode::Write);

            srrhi::CortaoDebugInputs inputs;
            inputs.SetAO(debugSource);
            inputs.SetDebugOutput(debugTarget, 0);

            g_Renderer.AddComputePass({
                .commandList = commandList,
                .shaderID = ShaderID::CORTAODEBUG_CORTAODEBUG_CSMAIN,
                .bindingSetDesc = Renderer::CreateBindingSetDesc(inputs),
                .dispatchParams = {
                    .x = DivideAndRoundUp(m_Width, 8u),
                    .y = DivideAndRoundUp(m_Height, 8u),
                    .z = 1u
                }
            });
        }
    }

    const char* GetName() const override { return "CortaoRenderer"; }

private:
    void LoadOccluderLookup()
    {
        const std::filesystem::path path =
            std::filesystem::path(SDL_GetBasePath()) / "cortao" / "24x24x16x16_R16_UINT.bin";

        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file.is_open())
        {
            SDL_LOG_ASSERT_FAIL("Failed to load CORTAO occluder lookup table",
                                "Failed to open %s; CORTAO is disabled for this session",
                                path.generic_string().c_str());
            return;
        }

        const std::streamoff fileSize = file.tellg();
        const size_t expectedSize = size_t(kLutWidth) * kLutHeight * kLutDepth * sizeof(uint16_t);
        if (fileSize < 0 || size_t(fileSize) != expectedSize)
        {
            SDL_LOG_ASSERT_FAIL("Failed to load CORTAO occluder lookup table",
                                "%s is %lld bytes, expected %zu",
                                path.generic_string().c_str(), (long long)fileSize, expectedSize);
            return;
        }

        file.seekg(0, std::ios::beg);
        std::vector<uint16_t> data(expectedSize / sizeof(uint16_t));
        if (!file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(expectedSize)))
        {
            SDL_LOG_ASSERT_FAIL("Failed to load CORTAO occluder lookup table", "Failed to read %s",
                                path.generic_string().c_str());
            return;
        }

        nvrhi::TextureDesc desc;
        desc.width = kLutWidth;
        desc.height = kLutHeight;
        desc.depth = kLutDepth;
        desc.dimension = nvrhi::TextureDimension::Texture3D;
        desc.format = nvrhi::Format::R16_UINT;
        desc.mipLevels = 1;
        desc.isShaderResource = true;
        desc.initialState = nvrhi::ResourceStates::ShaderResource;
        desc.keepInitialState = true;
        desc.debugName = "CortaoOccluderLookup";

        m_OccluderLookup = g_Renderer.m_RHI->m_NvrhiDevice->createTexture(desc);
        SDL_assert(m_OccluderLookup && "CORTAO occluder lookup texture must be created");

        nvrhi::CommandListHandle cmd = g_Renderer.AcquireCommandList();
        ScopedCommandList scopedCmd{ cmd, "CortaoOccluderLookup" };
        UploadTexture(scopedCmd, m_OccluderLookup, desc, data.data(), expectedSize);
    }

    nvrhi::TextureHandle m_OccluderLookup;

    RGTextureHandle m_RG_Packed;
    RGTextureHandle m_RG_RawAO;
    RGTextureHandle m_RG_FilteredAO;

    uint32_t m_Width = 0;
    uint32_t m_Height = 0;
    uint32_t m_MipCount = 1;
    int m_SampleCount = 16;
    bool m_bFilter = true;
};

REGISTER_RENDERER(CortaoRenderer);
