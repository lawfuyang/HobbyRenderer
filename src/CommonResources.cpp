
#include "CommonResources.h"
#include "Renderer.h"
#include "TextureLoader.h"
#include "Utilities.h"
#include "Config.h"

CommonResources& CommonResources::GetInstance()
{
    return Renderer::GetInstance().m_CommonResources;
}

void CommonResources::Initialize()
{
    
    nvrhi::IDevice* device = g_Renderer.m_RHI->m_NvrhiDevice;
    nvrhi::GraphicsAPI api = device->getGraphicsAPI();

    // Helper lambda to create samplers with error checking
    auto createSampler = [device](const char* name, const nvrhi::SamplerDesc& desc) -> nvrhi::SamplerHandle
    {
        nvrhi::SamplerHandle sampler = device->createSampler(desc);
        if (!sampler)
        {
            SDL_LOG_ASSERT_FAIL("Failed to create common sampler", "[CommonResources] Failed to create %s sampler", name);
        }
        return sampler;
    };

    // Create common samplers (all must succeed)
    {
        nvrhi::SamplerDesc desc;
        desc.setAllFilters(true);
        desc.setAllAddressModes(nvrhi::SamplerAddressMode::ClampToEdge);
        LinearClamp = createSampler("LinearClamp", desc);
    }
    {
        nvrhi::SamplerDesc desc;
        desc.setAllFilters(true);
        desc.setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
        LinearWrap = createSampler("LinearWrap", desc);
    }
    {
        nvrhi::SamplerDesc desc;
        desc.setAllFilters(false);
        desc.setAllAddressModes(nvrhi::SamplerAddressMode::ClampToEdge);
        PointClamp = createSampler("PointClamp", desc);
    }
    {
        nvrhi::SamplerDesc desc;
        desc.setAllFilters(false);
        desc.setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
        PointWrap = createSampler("PointWrap", desc);
    }
    {
        nvrhi::SamplerDesc desc;
        desc.setAllFilters(true);
        desc.setAllAddressModes(nvrhi::SamplerAddressMode::ClampToEdge);
        desc.setMaxAnisotropy(16.0f);
        AnisotropicClamp = createSampler("AnisotropicClamp", desc);
    }
    {
        nvrhi::SamplerDesc desc;
        desc.setAllFilters(true);
        desc.setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
        desc.setMaxAnisotropy(16.0f);
        AnisotropicWrap = createSampler("AnisotropicWrap", desc);
    }
    {
        nvrhi::SamplerDesc desc;
        desc.setAllFilters(true);
        desc.setAllAddressModes(nvrhi::SamplerAddressMode::ClampToEdge);
        desc.reductionType = nvrhi::SamplerReductionType::Maximum;
        MaxReductionClamp = createSampler("MaxReductionClamp", desc);
    }
    {
        nvrhi::SamplerDesc desc;
        desc.setAllFilters(true);
        desc.setAllAddressModes(nvrhi::SamplerAddressMode::ClampToEdge);
        desc.reductionType = nvrhi::SamplerReductionType::Minimum;
        MinReductionClamp = createSampler("MinReductionClamp", desc);
    }
    {
        nvrhi::SamplerDesc desc;
        desc.setAllFilters(true);
        desc.setAllAddressModes(nvrhi::SamplerAddressMode::Border);
        desc.borderColor = nvrhi::Color(1.0f, 1.0f, 1.0f, 1.0f);
        LinearClampBorderWhite = createSampler("LinearClampBorderWhite", desc);
    }
    {
        nvrhi::SamplerDesc desc;
        desc.setAllFilters(false);  // point filtering
        desc.setAllAddressModes(nvrhi::SamplerAddressMode::ClampToEdge);
        desc.reductionType = nvrhi::SamplerReductionType::Maximum;
        PointMaxReductionClamp = createSampler("PointMaxReductionClamp", desc);
    }
    {
        nvrhi::SamplerDesc desc;
        desc.setAllFilters(false);  // point filtering
        desc.setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
        desc.reductionType = nvrhi::SamplerReductionType::Maximum;
        PointMaxReductionWrap = createSampler("PointMaxReductionWrap", desc);
    }

    // Register common samplers with global sampler descriptor heap
    g_Renderer.RegisterSamplerAtIndex(srrhi::CommonConsts::SAMPLER_ANISOTROPIC_CLAMP_INDEX, AnisotropicClamp);
    g_Renderer.RegisterSamplerAtIndex(srrhi::CommonConsts::SAMPLER_ANISOTROPIC_WRAP_INDEX, AnisotropicWrap);
    g_Renderer.RegisterSamplerAtIndex(srrhi::CommonConsts::SAMPLER_POINT_CLAMP_INDEX, PointClamp);
    g_Renderer.RegisterSamplerAtIndex(srrhi::CommonConsts::SAMPLER_POINT_WRAP_INDEX, PointWrap);
    g_Renderer.RegisterSamplerAtIndex(srrhi::CommonConsts::SAMPLER_LINEAR_CLAMP_INDEX, LinearClamp);
    g_Renderer.RegisterSamplerAtIndex(srrhi::CommonConsts::SAMPLER_LINEAR_WRAP_INDEX, LinearWrap);
    g_Renderer.RegisterSamplerAtIndex(srrhi::CommonConsts::SAMPLER_MIN_REDUCTION_INDEX, MinReductionClamp);
    g_Renderer.RegisterSamplerAtIndex(srrhi::CommonConsts::SAMPLER_MAX_REDUCTION_INDEX, MaxReductionClamp);
    g_Renderer.RegisterSamplerAtIndex(srrhi::CommonConsts::SAMPLER_LINEAR_CLAMP_BORDER_WHITE_INDEX, LinearClampBorderWhite);
    g_Renderer.RegisterSamplerAtIndex(srrhi::CommonConsts::SAMPLER_POINT_MAX_REDUCTION_CLAMP_INDEX, PointMaxReductionClamp);
    g_Renderer.RegisterSamplerAtIndex(srrhi::CommonConsts::SAMPLER_POINT_MAX_REDUCTION_WRAP_INDEX, PointMaxReductionWrap);

    // Initialize common raster states
    // Solid, no cull
    RasterCullNone.fillMode = nvrhi::RasterFillMode::Solid;
    RasterCullNone.cullMode = nvrhi::RasterCullMode::None;

    // Solid, back-face cull
    RasterCullBack.fillMode = nvrhi::RasterFillMode::Solid;
    RasterCullBack.cullMode = nvrhi::RasterCullMode::Back;

    // Solid, front-face cull
    RasterCullFront.fillMode = nvrhi::RasterFillMode::Solid;
    RasterCullFront.cullMode = nvrhi::RasterCullMode::Front;

    // Wireframe, no cull
    RasterWireframeNoCull.fillMode = nvrhi::RasterFillMode::Wireframe;
    RasterWireframeNoCull.cullMode = nvrhi::RasterCullMode::None;

    // Initialize common blend states
    {
        using BF = nvrhi::BlendFactor;
        using BO = nvrhi::BlendOp;

        // Opaque: blending disabled
        BlendTargetOpaque = nvrhi::BlendState::RenderTarget{};
        BlendTargetOpaque.blendEnable = false;

        // Standard alpha blending (straight alpha)
        BlendTargetAlpha = nvrhi::BlendState::RenderTarget{};
        BlendTargetAlpha.blendEnable = true;
        BlendTargetAlpha.srcBlend = BF::SrcAlpha;
        BlendTargetAlpha.destBlend = BF::InvSrcAlpha;
        BlendTargetAlpha.blendOp = BO::Add;
        BlendTargetAlpha.srcBlendAlpha = BF::One;
        BlendTargetAlpha.destBlendAlpha = BF::InvSrcAlpha;
        BlendTargetAlpha.blendOpAlpha = BO::Add;

        // Premultiplied alpha
        BlendTargetPremultipliedAlpha = nvrhi::BlendState::RenderTarget{};
        BlendTargetPremultipliedAlpha.blendEnable = true;
        BlendTargetPremultipliedAlpha.srcBlend = BF::One;
        BlendTargetPremultipliedAlpha.destBlend = BF::InvSrcAlpha;
        BlendTargetPremultipliedAlpha.blendOp = BO::Add;
        BlendTargetPremultipliedAlpha.srcBlendAlpha = BF::One;
        BlendTargetPremultipliedAlpha.destBlendAlpha = BF::InvSrcAlpha;
        BlendTargetPremultipliedAlpha.blendOpAlpha = BO::Add;

        // Additive
        BlendTargetAdditive = nvrhi::BlendState::RenderTarget{};
        BlendTargetAdditive.blendEnable = true;
        BlendTargetAdditive.srcBlend = BF::One;
        BlendTargetAdditive.destBlend = BF::One;
        BlendTargetAdditive.blendOp = BO::Add;
        BlendTargetAdditive.srcBlendAlpha = BF::One;
        BlendTargetAdditive.destBlendAlpha = BF::One;
        BlendTargetAdditive.blendOpAlpha = BO::Add;

        // Multiply
        BlendTargetMultiply = nvrhi::BlendState::RenderTarget{};
        BlendTargetMultiply.blendEnable = true;
        BlendTargetMultiply.srcBlend = BF::DstColor;
        BlendTargetMultiply.destBlend = BF::Zero;
        BlendTargetMultiply.blendOp = BO::Add;
        BlendTargetMultiply.srcBlendAlpha = BF::DstAlpha;
        BlendTargetMultiply.destBlendAlpha = BF::Zero;
        BlendTargetMultiply.blendOpAlpha = BO::Add;

        // ImGui blend (straight alpha, matches imgui implementation)
        BlendTargetImGui = BlendTargetAlpha;

        // WBOIT revealage: dst = dst * (1 - src.r), i.e. the running product of (1 - alpha) over the transparent
        // fragments. InvSrcColor reads the R channel the reveal target stores, which has no alpha of its own.
        BlendTargetWboitReveal = nvrhi::BlendState::RenderTarget{};
        BlendTargetWboitReveal.blendEnable = true;
        BlendTargetWboitReveal.srcBlend = BF::Zero;
        BlendTargetWboitReveal.destBlend = BF::InvSrcColor;
        BlendTargetWboitReveal.blendOp = BO::Add;
        BlendTargetWboitReveal.srcBlendAlpha = BF::Zero;
        BlendTargetWboitReveal.destBlendAlpha = BF::InvSrcAlpha;
        BlendTargetWboitReveal.blendOpAlpha = BO::Add;

        // WBOIT composite over the lit HDR: result = colour * (1 - reveal) + dst * reveal, with `reveal` in the
        // composite output's alpha, so InvSrcAlpha scales the source by the opacity and SrcAlpha scales the dst.
        BlendTargetWboitComposite = nvrhi::BlendState::RenderTarget{};
        BlendTargetWboitComposite.blendEnable = true;
        BlendTargetWboitComposite.srcBlend = BF::InvSrcAlpha;
        BlendTargetWboitComposite.destBlend = BF::SrcAlpha;
        BlendTargetWboitComposite.blendOp = BO::Add;
        BlendTargetWboitComposite.srcBlendAlpha = BF::One;
        BlendTargetWboitComposite.destBlendAlpha = BF::InvSrcAlpha;
        BlendTargetWboitComposite.blendOpAlpha = BO::Add;

        // Linked-list OIT resolve: the pixel outputs (premultiplied colour C, transmittance T) and this blend gives
        // C + T * background, i.e. the exact over-operator for the sorted transparent stack on top of the lit HDR.
        BlendTargetOitResolve = nvrhi::BlendState::RenderTarget{};
        BlendTargetOitResolve.blendEnable = true;
        BlendTargetOitResolve.srcBlend = BF::One;
        BlendTargetOitResolve.destBlend = BF::SrcAlpha;
        BlendTargetOitResolve.blendOp = BO::Add;
        BlendTargetOitResolve.srcBlendAlpha = BF::One;
        BlendTargetOitResolve.destBlendAlpha = BF::Zero;
        BlendTargetOitResolve.blendOpAlpha = BO::Add;

        // A write that leaves the target untouched: src*0 + dst*1 == dst. The linked-list gather needs a colour
        // attachment (a depth-only framebuffer does not depth-test reliably), so it points at HDR and discards
        // every fragment through this blend.
        BlendTargetDiscard = nvrhi::BlendState::RenderTarget{};
        BlendTargetDiscard.blendEnable = true;
        BlendTargetDiscard.srcBlend = BF::Zero;
        BlendTargetDiscard.destBlend = BF::One;
        BlendTargetDiscard.blendOp = BO::Add;
        BlendTargetDiscard.srcBlendAlpha = BF::Zero;
        BlendTargetDiscard.destBlendAlpha = BF::One;
        BlendTargetDiscard.blendOpAlpha = BO::Add;
    }

    // Initialize common depth-stencil states
    {
        // Disabled: no test, no write
        DepthDisabled = nvrhi::DepthStencilState{};
        DepthDisabled.depthTestEnable = false;
        DepthDisabled.depthWriteEnable = false;
        DepthDisabled.stencilEnable = false;

        // Read-only (GreaterEqual for reversed-Z)
        DepthRead = nvrhi::DepthStencilState{};
        DepthRead.depthTestEnable = true;
        DepthRead.depthWriteEnable = false;
        DepthRead.depthFunc = nvrhi::ComparisonFunc::GreaterOrEqual;
        DepthRead.stencilEnable = false;

        // Read-write (GreaterEqual for reversed-Z)
        DepthReadWrite = nvrhi::DepthStencilState{};
        DepthReadWrite.depthTestEnable = true;
        DepthReadWrite.depthWriteEnable = true;
        DepthReadWrite.depthFunc = nvrhi::ComparisonFunc::GreaterOrEqual;
        DepthReadWrite.stencilEnable = false;

        // GreaterEqual read-only
        DepthGreaterRead = nvrhi::DepthStencilState{};
        DepthGreaterRead.depthTestEnable = true;
        DepthGreaterRead.depthWriteEnable = false;
        DepthGreaterRead.depthFunc = nvrhi::ComparisonFunc::GreaterOrEqual;
        DepthGreaterRead.stencilEnable = false;

        // GreaterEqual read-write
        DepthGreaterReadWrite = nvrhi::DepthStencilState{};
        DepthGreaterReadWrite.depthTestEnable = true;
        DepthGreaterReadWrite.depthWriteEnable = true;
        DepthGreaterReadWrite.depthFunc = nvrhi::ComparisonFunc::GreaterOrEqual;
        DepthGreaterReadWrite.stencilEnable = false;
    }

    // Create default textures
    {
        // Helper lambda to create default textures
        auto createDefaultTexture = [device](const char* name, nvrhi::TextureDimension dimension = nvrhi::TextureDimension::Texture2D, nvrhi::Format format = nvrhi::Format::RGBA8_UNORM, bool isUAV = false) -> nvrhi::TextureHandle
        {
            nvrhi::TextureDesc desc;
            desc.width = 1;
            desc.height = 1;
            desc.format = format;
            desc.dimension = dimension;
            desc.isShaderResource = true;
            desc.isUAV = isUAV;
            desc.initialState = isUAV ? nvrhi::ResourceStates::UnorderedAccess : nvrhi::ResourceStates::ShaderResource;
            desc.keepInitialState = true;
            desc.debugName = name;

            nvrhi::TextureHandle texture = device->createTexture(desc);
            if (!texture)
            {
                SDL_LOG_ASSERT_FAIL("Failed to create default texture", "[CommonResources] Failed to create %s texture", name);
                return nullptr;
            }

            return texture;
        };

        // Create the textures
        DefaultTextureBlack = createDefaultTexture("DefaultBlack");
        DefaultTextureWhite = createDefaultTexture("DefaultWhite");
        DefaultTexture3DWhite = createDefaultTexture("Default3DWhite", nvrhi::TextureDimension::Texture3D);
        DefaultTextureGray = createDefaultTexture("DefaultGray");
        DefaultTextureNormal = createDefaultTexture("DefaultNormal");
        DefaultTexturePBR = createDefaultTexture("DefaultPBR", nvrhi::TextureDimension::Texture2D, nvrhi::Format::RGBA8_UNORM); // ORM: Occlusion = 1, Metallic=0, Roughness=1

        // Create dummy UAV texture
        DummyUAVTexture = createDefaultTexture("DummyUAV", nvrhi::TextureDimension::Texture2D, nvrhi::Format::R32_FLOAT, true);
        DummyUAVTextureArray = createDefaultTexture("DummyUAVArray", nvrhi::TextureDimension::Texture2DArray, nvrhi::Format::R32_FLOAT, true);
        DummyUAVTexture4 = createDefaultTexture("DummyUAV4", nvrhi::TextureDimension::Texture2D, nvrhi::Format::RGBA32_FLOAT, true);
        DummySRVTexture = createDefaultTexture("DummySRV", nvrhi::TextureDimension::Texture2D, nvrhi::Format::R32_FLOAT, false);
        DummySRVTextureArray = createDefaultTexture("DummySRVArray", nvrhi::TextureDimension::Texture2DArray, nvrhi::Format::R32_FLOAT, false);
        DummySRVTexture4 = createDefaultTexture("DummySRV4", nvrhi::TextureDimension::Texture2D, nvrhi::Format::RGBA32_FLOAT, false);
        DummySRVFloat4Array = createDefaultTexture("DummySRVFloat4Array", nvrhi::TextureDimension::Texture2DArray, nvrhi::Format::RGBA32_FLOAT, false);

        // DummySRVByteAddressBuffer
        {
            nvrhi::BufferDesc bufferDesc;
            bufferDesc.byteSize = 16;
            bufferDesc.canHaveRawViews = true;
            bufferDesc.initialState = nvrhi::ResourceStates::ShaderResource;
            bufferDesc.debugName = "DummySRVByteAddressBuffer";
            DummySRVByteAddressBuffer = device->createBuffer(bufferDesc);
        }

        // DummyUAVByteAddressBuffer
        {
            nvrhi::BufferDesc bufferDesc;
            bufferDesc.byteSize = 16;
            bufferDesc.canHaveRawViews = true;
            bufferDesc.canHaveUAVs = true;
            bufferDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
            bufferDesc.debugName = "DummyUAVByteAddressBuffer";
            DummyUAVByteAddressBuffer = device->createBuffer(bufferDesc);
        }

        // DummySRVTypedBuffer
        {
            nvrhi::BufferDesc bufferDesc;
            bufferDesc.byteSize = 16;
            bufferDesc.canHaveTypedViews = true;
            bufferDesc.format = nvrhi::Format::R32_UINT; // Example format
            bufferDesc.initialState = nvrhi::ResourceStates::ShaderResource;
            bufferDesc.debugName = "DummySRVTypedBuffer";
            DummySRVTypedBuffer = device->createBuffer(bufferDesc);
        }

        // DummyUAVTypedBuffer
        {
            nvrhi::BufferDesc bufferDesc;
            bufferDesc.byteSize = 16;
            bufferDesc.canHaveUAVs = true;
            bufferDesc.canHaveTypedViews = true;
            bufferDesc.format = nvrhi::Format::R32_UINT; // Example format
            bufferDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
            bufferDesc.debugName = "DummyUAVTypedBuffer";
            DummyUAVTypedBuffer = device->createBuffer(bufferDesc);
        }

        // ── Unit-sphere mesh ────────────────────
        {
            constexpr uint32_t kRadial   = 32;
            constexpr uint32_t kVertical = 16;

            std::vector<float>    pos;
            std::vector<uint16_t> idx;

            // +Y pole
            pos.insert(pos.end(), { 0.0f, 1.0f, 0.0f });

            // Middle rings
            for (uint32_t lat = 1; lat < kVertical; ++lat)
            {
                float phi = 3.14159265f * (float)lat / (float)kVertical;
                float y   = cosf(phi);
                float r   = sinf(phi);
                for (uint32_t lon = 0; lon < kRadial; ++lon)
                {
                    float theta = 2.0f * 3.14159265f * (float)lon / (float)kRadial;
                    pos.insert(pos.end(), { r * cosf(theta), y, r * sinf(theta) });
                }
            }

            // -Y pole
            pos.insert(pos.end(), { 0.0f, -1.0f, 0.0f });
            const uint32_t botIdx = 1 + (kVertical - 1) * kRadial;

            // Top cap indices
            for (uint32_t lon = 0; lon < kRadial; ++lon)
            {
                idx.push_back(0);
                idx.push_back((uint16_t)(1 + (lon + 1) % kRadial));
                idx.push_back((uint16_t)(1 + lon));
            }

            // Middle rings
            for (uint32_t lat = 0; lat < kVertical - 2; ++lat)
            {
                uint16_t ringA = (uint16_t)(1 + lat * kRadial);
                uint16_t ringB = (uint16_t)(1 + (lat + 1) * kRadial);
                for (uint32_t lon = 0; lon < kRadial; ++lon)
                {
                    uint16_t nl = (uint16_t)((lon + 1) % kRadial);
                    uint16_t a0 = ringA + (uint16_t)lon;
                    uint16_t b0 = ringB + (uint16_t)lon;
                    uint16_t a1 = ringA + nl;
                    uint16_t b1 = ringB + nl;
                    idx.push_back(a0);
                    idx.push_back(b0);
                    idx.push_back(a1);
                    idx.push_back(a1);
                    idx.push_back(b0);
                    idx.push_back(b1);
                }
            }

            // Bottom cap indices
            for (uint32_t lon = 0; lon < kRadial; ++lon)
            {
                uint16_t r1 = (uint16_t)(botIdx - kRadial + lon);
                uint16_t r2 = (uint16_t)(botIdx - kRadial + (lon + 1) % kRadial);
                idx.push_back(r1);
                idx.push_back(r2);
                idx.push_back((uint16_t)botIdx);
            }

            UnitSphereMesh.m_IndexCount = (uint32_t)idx.size();

            // Create vertex buffer
            {
                nvrhi::BufferDesc d;
                d.byteSize        = pos.size() * sizeof(float);
                d.structStride    = 12;
                d.debugName       = "UnitSphereVB";
                d.isAccelStructBuildInput = true;
                d.initialState    = nvrhi::ResourceStates::ShaderResource;
                d.keepInitialState = true;
                UnitSphereMesh.m_VertexBuffer = device->createBuffer(d);
            }

            // Create index buffer
            {
                nvrhi::BufferDesc d;
                d.byteSize        = idx.size() * sizeof(uint16_t);
                d.format          = nvrhi::Format::R16_UINT;
                d.debugName       = "UnitSphereIB";
                d.isAccelStructBuildInput = true;
                d.initialState    = nvrhi::ResourceStates::ShaderResource;
                d.keepInitialState = true;
                UnitSphereMesh.m_IndexBuffer = device->createBuffer(d);
            }

            // Upload VB + IB and build BLAS in a single command list
            {
                nvrhi::CommandListHandle cl = g_Renderer.AcquireCommandList();
                ScopedCommandList       sc{ cl, "SphereMesh" };

                sc->writeBuffer(UnitSphereMesh.m_VertexBuffer, pos.data(), pos.size() * sizeof(float));
                sc->writeBuffer(UnitSphereMesh.m_IndexBuffer,  idx.data(), idx.size() * sizeof(uint16_t));

                nvrhi::rt::GeometryTriangles tris;
                tris.indexBuffer  = UnitSphereMesh.m_IndexBuffer;
                tris.vertexBuffer = UnitSphereMesh.m_VertexBuffer;
                tris.indexFormat  = nvrhi::Format::R16_UINT;
                tris.vertexFormat = nvrhi::Format::RGB32_FLOAT;
                tris.indexCount   = UnitSphereMesh.m_IndexCount;
                tris.vertexCount  = (uint32_t)(pos.size() / 3);
                tris.vertexStride = 12;

                nvrhi::rt::GeometryDesc geo;
                geo.setTriangles(tris);
                geo.flags        = nvrhi::rt::GeometryFlags::Opaque;
                geo.geometryType = nvrhi::rt::GeometryType::Triangles;

                nvrhi::rt::AccelStructDesc blasDesc;
                blasDesc.bottomLevelGeometries = { geo };
                blasDesc.debugName             = "UnitSphereBLAS";
                blasDesc.buildFlags            = nvrhi::rt::AccelStructBuildFlags::PreferFastTrace;

                UnitSphereMesh.m_BLAS = device->createAccelStruct(blasDesc);
                nvrhi::utils::BuildBottomLevelAccelStruct(sc, UnitSphereMesh.m_BLAS, blasDesc);
            }
        }

        // Upload texture data using renderer's command list management
        nvrhi::CommandListHandle cmd = g_Renderer.AcquireCommandList();
        ScopedCommandList commandList{ cmd, "CommonResources_DefaultTextures" };
        
        const char* basePath = SDL_GetBasePath();
        const Config& config = Config::Get();

        // Load Bruneton Atmosphere textures
        auto LoadBruneton = [&](const char* filename, const char* debugName, nvrhi::TextureHandle& outTexture, uint32_t width, uint32_t height, uint32_t depth = 1)
        {
            std::filesystem::path path = std::filesystem::path(basePath) / "bruneton" / filename;
            std::ifstream file(path, std::ios::binary | std::ios::ate);
            if (!file.is_open())
            {
                SDL_LOG_ASSERT_FAIL("Failed to load Bruneton texture", "Failed to open %s", path.generic_string().c_str());
                return;
            }

            const std::streamoff fileSize = file.tellg();
            if (fileSize < 0 || (static_cast<uint64_t>(fileSize) % sizeof(float)) != 0)
            {
                SDL_LOG_ASSERT_FAIL("Failed to load Bruneton texture", "Bad file size for %s", path.generic_string().c_str());
                return;
            }

            const size_t size = static_cast<size_t>(fileSize);
            file.seekg(0, std::ios::beg);
            std::vector<float> data(size / sizeof(float));
            if (!file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size)))
            {
                SDL_LOG_ASSERT_FAIL("Failed to load Bruneton texture", "Failed to read %s", path.generic_string().c_str());
                return;
            }

            const bool bUseHalfFloat = true; // We can use half float since the data is mostly low dynamic range, and it saves memory and bandwidth

            nvrhi::TextureDesc desc;
            desc.width = width;
            desc.height = height;
            desc.depth = depth;
            desc.dimension = (depth > 1) ? nvrhi::TextureDimension::Texture3D : nvrhi::TextureDimension::Texture2D;
            desc.format = bUseHalfFloat ? nvrhi::Format::RGBA16_FLOAT : nvrhi::Format::RGBA32_FLOAT;
            desc.isShaderResource = true;
            desc.debugName = debugName;
            desc.initialState = nvrhi::ResourceStates::ShaderResource;
            desc.keepInitialState = true;

            outTexture = device->createTexture(desc);
            SDL_assert(outTexture);

            if (bUseHalfFloat)
            {
                std::vector<uint16_t> halfData(data.size());
                for (size_t i = 0; i < data.size(); ++i)
                {
                    halfData[i] = DirectX::PackedVector::XMConvertFloatToHalf(data[i]);
                }

                ::UploadTexture(commandList, outTexture, desc, halfData.data(), halfData.size() * sizeof(uint16_t));
            }
            else
            {
                ::UploadTexture(commandList, outTexture, desc, data.data(), data.size() * sizeof(float));
            }
        };

        // Bruneton constants (use shared ShaderShared.h values)
        LoadBruneton("transmittance.dat", "BrunetonTransmittance", BrunetonTransmittance, srrhi::CommonConsts::TRANSMITTANCE_TEXTURE_WIDTH, srrhi::CommonConsts::TRANSMITTANCE_TEXTURE_HEIGHT);
        LoadBruneton("scattering.dat", "BrunetonScattering", BrunetonScattering, srrhi::CommonConsts::SCATTERING_TEXTURE_WIDTH, srrhi::CommonConsts::SCATTERING_TEXTURE_HEIGHT, srrhi::CommonConsts::SCATTERING_TEXTURE_DEPTH); // WIDTH=NU_SIZE*MU_S_SIZE, HEIGHT=srrhi::CommonConsts::SCATTERING_TEXTURE_MU_SIZE, DEPTH=srrhi::CommonConsts::SCATTERING_TEXTURE_R_SIZE
        LoadBruneton("irradiance.dat", "BrunetonIrradiance", BrunetonIrradiance, srrhi::CommonConsts::IRRADIANCE_TEXTURE_WIDTH, srrhi::CommonConsts::IRRADIANCE_TEXTURE_HEIGHT);

        // Blue noise texture (2-channel, tiling LDR)
        {
            nvrhi::TextureDesc desc;
            std::unique_ptr<MemoryMappedDataReader> data;
            std::filesystem::path bnPath = std::filesystem::path(basePath) / ".." / "external" / "LDR_RG01_0.png";
            LoadSTBITexture(bnPath.generic_string(), desc, data);
            desc.debugName = "BlueNoiseTexture";
            BlueNoiseTexture = device->createTexture(desc);
            SDL_assert(BlueNoiseTexture);
            ::UploadTexture(commandList, BlueNoiseTexture, desc, data->GetData(), data->GetSize());
        }

        // Black texture
        uint32_t blackPixel = 0xFF000000; // RGBA(0,0,0,255)
        commandList->writeTexture(DefaultTextureBlack, 0, 0, &blackPixel, sizeof(uint32_t), 0);

        // White texture
        uint32_t whitePixel = 0xFFFFFFFF; // RGBA(255,255,255,255)
        commandList->writeTexture(DefaultTextureWhite, 0, 0, &whitePixel, sizeof(uint32_t), 0);
        commandList->writeTexture(DefaultTexture3DWhite, 0, 0, &whitePixel, sizeof(uint32_t), 0);

        // Gray texture
        uint32_t grayPixel = 0xFF808080; // RGBA(128,128,128,255)
        commandList->writeTexture(DefaultTextureGray, 0, 0, &grayPixel, sizeof(uint32_t), 0);

        // Normal texture
        uint32_t normalPixel = 0xFFFF8080; // RGBA(128,128,255,255) - note: ABGR order in memory
        commandList->writeTexture(DefaultTextureNormal, 0, 0, &normalPixel, sizeof(uint32_t), 0);

        // PBR texture (ORM: Occlusion=1, Roughness=1, Metallic=0)
        uint16_t pbrPixel = 0xFF00; // RGBA(255,0,255,255) in RG8, note: ABGR order in memory - Occlusion=1 (R=255), Metallic=0 (G=0), Roughness=1 (B=255)
        commandList->writeTexture(DefaultTexturePBR, 0, 0, &pbrPixel, sizeof(uint32_t), 0);

        { const float zero = 0.0f; commandList->writeTexture(DummySRVTextureArray, 0, 0, &zero, sizeof(zero)); }
        { const float zeros[4] = {}; commandList->writeTexture(DummySRVFloat4Array, 0, 0, zeros, sizeof(zeros)); }

        commandList->setPermanentTextureState(DefaultTextureBlack, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentTextureState(DefaultTextureWhite, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentTextureState(DefaultTexture3DWhite, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentTextureState(DefaultTextureGray, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentTextureState(DefaultTextureNormal, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentTextureState(DefaultTexturePBR, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentTextureState(DummyUAVTexture, nvrhi::ResourceStates::UnorderedAccess);
        commandList->setPermanentTextureState(DummyUAVTextureArray, nvrhi::ResourceStates::UnorderedAccess);
        commandList->setPermanentTextureState(DummyUAVTexture4, nvrhi::ResourceStates::UnorderedAccess);
        commandList->setPermanentTextureState(DummySRVTexture, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentTextureState(DummySRVTextureArray, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentTextureState(DummySRVFloat4Array, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentTextureState(DummySRVTexture4, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentTextureState(BrunetonTransmittance, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentTextureState(BrunetonScattering, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentTextureState(BrunetonIrradiance, nvrhi::ResourceStates::ShaderResource);

        commandList->setPermanentBufferState(DummySRVByteAddressBuffer, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentBufferState(DummyUAVByteAddressBuffer, nvrhi::ResourceStates::UnorderedAccess);
        commandList->setPermanentBufferState(DummySRVTypedBuffer, nvrhi::ResourceStates::ShaderResource);
        commandList->setPermanentBufferState(DummyUAVTypedBuffer, nvrhi::ResourceStates::UnorderedAccess);

        // Note: Default textures are registered later in Renderer::Initialize after bindless system is set up
    }

    SDL_Log("[CommonResources] Initialized successfully");
}

nvrhi::BufferHandle CommonResources::GetOrCreateDummyStructured(std::unordered_map<uint32_t, nvrhi::BufferHandle>& cache,
                                                               uint32_t structStride, bool bUav) const
{
    // Passes record on several threads, so the cache is filled under a lock and the device is never asked for two
    // placeholders at once. A slot that has been seen costs a lookup and nothing else.
    const std::lock_guard lock{ m_DummyStructuredMutex };

    const auto it = cache.find(structStride);
    if (it != cache.end())
        return it->second;

    nvrhi::BufferDesc desc;
    desc.byteSize = uint64_t(structStride) * 4;   // a shader that writes into the placeholder stays inside it
    desc.structStride = structStride;
    desc.canHaveUAVs = bUav;
    // The state is the one every binding of the placeholder expects, so nvrhi's own tracking has a starting point
    // and puts it back there after each list that uses it.
    desc.initialState = bUav ? nvrhi::ResourceStates::UnorderedAccess : nvrhi::ResourceStates::ShaderResource;
    desc.keepInitialState = true;
    desc.debugName = std::string{ bUav ? "DummyUAVStructured" : "DummySRVStructured" } + std::to_string(structStride);

    nvrhi::BufferHandle buffer = g_Renderer.m_RHI->m_NvrhiDevice->createBuffer(desc);
    SDL_assert(buffer != nullptr && "Failed to create a structured placeholder");
    cache.emplace(structStride, buffer);
    return buffer;
}

nvrhi::BufferHandle CommonResources::GetDummyStructuredSRV(uint32_t structStride) const
{
    return GetOrCreateDummyStructured(m_DummyStructuredSRV, structStride, false);
}

nvrhi::BufferHandle CommonResources::GetDummyStructuredUAV(uint32_t structStride) const
{
    return GetOrCreateDummyStructured(m_DummyStructuredUAV, structStride, true);
}

void CommonResources::RegisterDefaultTextures()
{
    

    // Register textures with the global bindless system
    g_Renderer.RegisterTextureAtIndex(srrhi::CommonConsts::DEFAULT_TEXTURE_BLACK, DefaultTextureBlack);
    g_Renderer.RegisterTextureAtIndex(srrhi::CommonConsts::DEFAULT_TEXTURE_WHITE, DefaultTextureWhite);
    g_Renderer.RegisterTextureAtIndex(srrhi::CommonConsts::DEFAULT_TEXTURE_GRAY, DefaultTextureGray);
    g_Renderer.RegisterTextureAtIndex(srrhi::CommonConsts::DEFAULT_TEXTURE_NORMAL, DefaultTextureNormal);
    g_Renderer.RegisterTextureAtIndex(srrhi::CommonConsts::DEFAULT_TEXTURE_PBR, DefaultTexturePBR);

    g_Renderer.RegisterTextureAtIndex(srrhi::CommonConsts::BRUNETON_TRANSMITTANCE_TEXTURE, BrunetonTransmittance);
    g_Renderer.RegisterTextureAtIndex(srrhi::CommonConsts::BRUNETON_SCATTERING_TEXTURE, BrunetonScattering);
    g_Renderer.RegisterTextureAtIndex(srrhi::CommonConsts::BRUNETON_IRRADIANCE_TEXTURE, BrunetonIrradiance);

    SDL_Log("[CommonResources] Default textures registered with bindless system");
}

// Every handle above releases itself here, while the device is still alive (see the note on
// GetInstance()). Nothing has to be nulled out by hand: the members' own destructors do it.
CommonResources::~CommonResources()
{
    SDL_Log("[CommonResources] Releasing shared GPU resources");
}
