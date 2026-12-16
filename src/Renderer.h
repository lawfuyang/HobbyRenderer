#pragma once

#include "Camera.h"
#include "CameraStateManager.h"
#include "CommonResources.h"
#include "Config.h"
#include "DirectStorage.h"
#include "GpuPassTimers.h"
#include "GraphicRHI.h"
#include "RenderGraph.h"
#include "Scene.h"
#include "srrhi.h"

#include "shaders/ShaderIDs.h"
#include "shaders/srrhi/cpp/Cluster.h"

// Streaming
#include "GeometryStreaming.h"
#include "Streaming/FeedbackManager.h"
#include "Streaming/AsyncTileIO.h"

// ============================================================================
// Renderer interface & registry
// ============================================================================

// Base interface for a render-graph pass.
//
// Renderers are discovered through RendererRegistry (see REGISTER_RENDERER),
// owned by Renderer::m_Renderers, and driven by
// Renderer::ScheduleAndRunAllRenderers().
class IRenderer
{
public:
    virtual ~IRenderer() = default;

    // ─── Lifecycle ───
    virtual void Initialize() {}
    virtual void PostSceneLoad() {}

    // ─── Render graph integration ───
    virtual bool Setup(RenderGraph& renderGraph) { return false; }
    virtual void Render(nvrhi::CommandListHandle commandList, const RenderGraph& renderGraph) {}
    virtual const char* GetName() const { return "Unnamed Renderer"; }

    virtual bool IsBasePassRenderer() const { return false; }

    // ─── Per-frame statistics (filled in by the render loop) ───
    // GPU time of this renderer's own scope comes from GpuPassTimers, which the Profiler panel reads.
    float m_CPUTime = 0.0f;
    bool m_bPassEnabled = false;

    // Set to true by ImGuiLayer when the indirect lighting technique switches TO this
    // renderer.  Each renderer is responsible for clearing its stale persistent
    // buffers/textures on the next Render() call and then resetting this flag.
    bool m_bClearOnNextRender = false;
};

// Global registry of renderer factories and live instances.
// Factories are added at static-init time by REGISTER_RENDERER; instances are
// created during Renderer::InitializeGPUStack() and looked up by name when
// the render graph is scheduled.
class RendererRegistry
{
public:
    using Creator = std::function<std::shared_ptr<IRenderer>()>;

    static void RegisterRenderer(const char* name, Creator creator)
    {
        s_Creators.push_back({ name, creator });
    }

    static const std::vector<std::pair<const char*, Creator>>& GetCreators()
    {
        return s_Creators;
    }

    // Thread-safe after static init: renderers are created during InitializeGPUStack
    // and looked up during ScheduleAndRunAllRenderers (both on main thread).
    static IRenderer* GetRenderer(const char* name)
    {
        return s_Renderers.at(name); // Throws if not found
    }

    static void SetRenderer(const char* name, IRenderer* renderer)
    {
        SDL_assert(s_Renderers.contains(name) == false && "Renderer already registered");
        s_Renderers[name] = renderer;
    }

private:
    inline static std::vector<std::pair<const char*, Creator>> s_Creators;
    inline static std::unordered_map<std::string, IRenderer*>  s_Renderers;
};

// ============================================================================
// Renderer registration
// ============================================================================

// Macro to register a renderer class.
// No longer creates cross-TU global pointers — renderers are stored in
// RendererRegistry and looked up by name.  This eliminates incremental-linker
// crashes where extern pointer relocations would go stale after a partial rebuild.
#define REGISTER_RENDERER(ClassName) \
static bool s_##ClassName##Registered = []() { \
    RendererRegistry::RegisterRenderer(#ClassName, []() { \
        auto renderer = std::make_shared<ClassName>(); \
        SDL_assert(renderer && "Failed to initialize renderer: " #ClassName ); \
        RendererRegistry::SetRenderer(#ClassName, renderer.get()); \
        return renderer; \
    }); \
    return true; \
}();

// ============================================================================
// Editor / debug UI
// ============================================================================

class ImGuiLayer
{
public:
    void Initialize();
    void Shutdown();
    void ProcessEvent(const SDL_Event& event);
    void UpdateFrame();
};

// ============================================================================
// Rendering mode
// ============================================================================

// Top-level rendering mode. The values mirror srrhi::CommonConsts::
// RENDERING_MODE_* so they can be forwarded to shaders verbatim.
enum class RenderingMode : uint32_t
{
    Normal = srrhi::CommonConsts::RENDERING_MODE_NORMAL,
    ReferencePathTracer = srrhi::CommonConsts::RENDERING_MODE_PATH_TRACER
};

// ============================================================================
// Renderer
// ============================================================================

// Owns the RHI device, swapchain, scene, render graph and every render pass.
//
// State is deliberately public: the main loop, the individual renderers and the
// ImGui layer read and write it directly. Reach the singleton via `g_Renderer`.
struct Renderer
{
public:
    SingletonFunctionsSimple(Renderer);

    // ─── Nested types ───

    struct ComputeDispatchParams
    {
        uint32_t x = 0, y = 0, z = 0; // For direct dispatch
        nvrhi::BufferHandle indirectBuffer = nullptr; // For indirect dispatch (if not null, dispatch is indirect)
        uint32_t indirectOffsetBytes = 0; // For indirect dispatch
    };

    struct RenderPassParams
    {
        nvrhi::CommandListHandle commandList;
        uint32_t shaderID = UINT32_MAX;
        nvrhi::BindingSetDesc bindingSetDesc;
        uint32_t registerSpace = 0;

        struct BindingSetDescAndRegisterSpace
        {
            nvrhi::BindingSetDesc bindingSetDesc;
            uint32_t registerSpace = 0;
        };
        std::vector<BindingSetDescAndRegisterSpace> additionalBindingSets;

        const void* pushConstants = nullptr;
        size_t pushConstantsSize = 0;
        bool bIncludeBindlessResources = true;
        // Compute specific
        ComputeDispatchParams dispatchParams;
        // Graphics specific
        nvrhi::FramebufferHandle framebuffer;
        nvrhi::DepthStencilState* depthStencilState = nullptr;
        nvrhi::BlendState::RenderTarget* blendState = nullptr;
        // Restricts the pass to a sub-rectangle of the framebuffer. Null covers the whole attachment, which is
        // what every pass but the debug overlays wants.
        const nvrhi::Viewport* viewport = nullptr;
    };

    // ─── Constants ───

    static constexpr float DEPTH_FAR = 0.0f;
    static constexpr nvrhi::Format DEPTH_FORMAT = nvrhi::Format::D24S8;
    static constexpr nvrhi::Format HDR_COLOR_FORMAT = nvrhi::Format::R11G11B10_FLOAT;
    static constexpr nvrhi::Format PATH_TRACER_HDR_COLOR_FORMAT = nvrhi::Format::RGBA32_FLOAT;
    static constexpr nvrhi::Format GBUFFER_ALBEDO_FORMAT    = nvrhi::Format::RGBA8_UNORM;
    static constexpr nvrhi::Format GBUFFER_NORMALS_FORMAT   = nvrhi::Format::RG16_FLOAT;
    static constexpr nvrhi::Format GBUFFER_ORM_FORMAT       = nvrhi::Format::RG8_UNORM;
    static constexpr nvrhi::Format GBUFFER_EMISSIVE_FORMAT  = nvrhi::Format::RGBA16_FLOAT;
    static constexpr nvrhi::Format GBUFFER_MOTION_FORMAT    = nvrhi::Format::RGBA16_FLOAT;

    // ─── Lifecycle ───
    void Initialize();
    void Run();
    void Shutdown();
    void ScheduleAndRunAllRenderers();

    // Scheduling for a debug view: the geometry chain plus whatever renderer produces the inspected
    // property. Passes that only shape the lit image (sky, transparency, the temporal and bloom chains,
    // the indirect techniques) stay out of the frame -- except RTXDI, which draws the ReGIR cell view
    // itself and gates itself back out of every other one.
    void ScheduleDebugView();

    // ─── Per-frame uploads (called by the main loop) ───

    // Upload any dirty instance transforms to the GPU and reset the dirty range.
    // Must be called once per frame before ScheduleAndRunAllRenderers() so that
    // the TLAS rebuild sees up-to-date RT instance descriptors.  Called explicitly
    // by RenderFrame() (main loop).
    void UploadDirtyInstanceTransforms();

    // Upload material constants for any materials whose dirty range is set
    // (m_MaterialDirtyRange.first <= second) and reset the range to clean.
    // Handles the case where m_Materials is empty or m_MaterialConstantsBuffer
    // is null (no-op).  Called explicitly by RenderFrame() (main loop).
    void UploadDirtyMaterialConstants();

    // ─── Mode & debug settings ───

    // The selected scene-inspection view (Config::m_DebugMode) and whether one is on at all.
    uint32_t GetDebugView() const { return static_cast<uint32_t>(Config::Get().m_DebugMode); }
    bool IsDebugViewActive() const { return GetDebugView() != static_cast<uint32_t>(srrhi::CommonConsts::DEBUG_MODE_NONE); }

    // True when this frame samples ReSTIR DI's composited output. A debug view replaces the lit image, so
    // only the ReGIR cell view -- which RTXDI produces itself -- keeps the technique alive.
    bool IsReSTIRDIUsed() const
    {
        if (!m_EnableReSTIRDI)
            return false;
        return !IsDebugViewActive() || GetDebugView() == static_cast<uint32_t>(srrhi::CommonConsts::DEBUG_MODE_REGIR_CELLS);
    }

    // True when SHARC takes part this frame. In the combined mode it only feeds ReSTIR GI's secondary rays,
    // so it has nothing to do unless ReSTIR DI/GI actually runs; a debug view bypasses the cache entirely.
    bool IsSHARCUsed() const
    {
        if (IsDebugViewActive())
            return false;
        if (m_IndirectLightingTechnique == srrhi::IndirectLightingMode::INDIRECT_LIGHTING_MODE_SHARC)
            return true;
        return m_IndirectLightingTechnique == srrhi::IndirectLightingMode::INDIRECT_LIGHTING_MODE_RESTIR_GI_SHARC &&
               IsReSTIRDIUsed();
    }

    // True when the full-resolution SHARC indirect is denoised this frame: the image DeferredRenderer
    // composes is then g_RG_SHARCIndirectDenoised rather than the raw query output. RTXDIRenderer owns that
    // denoiser, so it and the compose pass must ask the same question. A SHARC debug view draws a
    // visualization rather than radiance, which the denoiser would smear.
    bool IsSHARCIndirectDenoised() const
    {
        return IsSHARCUsed() && IsReSTIRDIUsed() && m_EnableReSTIRDenoising && m_SHARCDebugMode == 0;
    }

    // RT shadows belong to the lit image, which a debug view replaces; the rays are pure cost there.
    bool IsRTShadowEnabled() const { return m_EnableRTShadows && !IsDebugViewActive(); }

    // True when an AO solution takes part this frame. Neither technique has a reader in the reference path
    // tracer or in a debug view other than its own -- there it would be computed for nothing.
    bool IsAOUsed() const
    {
        if (!Config::Get().m_bEnableAO || m_Mode == RenderingMode::ReferencePathTracer)
            return false;
        if (IsDebugViewActive() && GetDebugView() != static_cast<uint32_t>(srrhi::CommonConsts::DEBUG_MODE_RTAO))
            return false;

        // The selected technique must actually be able to run: a consumer reads the attachment whenever this
        // returns true, so it has to agree with the producer's own gate.
        if (Config::Get().m_AOTechnique == AOTechnique::CORTAO)
            return true;

        // RTAO needs a current TLAS and a ray-tracable scene.
        return !m_Scene.IsRayTracingDisabled() && m_Scene.m_TLAS;
    }

    // RTAO additionally needs a current TLAS and a ray-tracable scene.
    bool IsRTAOUsed() const
    {
        return IsAOUsed() && Config::Get().m_AOTechnique == AOTechnique::RTAO;
    }

    // CORTAO is screen-space: no TLAS, no ray queries.
    bool IsCortaoUsed() const
    {
        return IsAOUsed() && Config::Get().m_AOTechnique == AOTechnique::CORTAO;
    }

    // Set whenever the rendering mode changes. The cluster LOD patch rewrites the TLAS instance descriptions every
    // raster frame, so entering a mode that traces LOD 0 geometry has to rebuild the TLAS from the CPU copy first.
    bool m_bRestoreLOD0TLAS = false;

    // Apply per-mode defaults for features that vary by rendering mode
    // (RT shadows, ReSTIR DI, indirect lighting technique).
    void ApplyRenderingModeDefaults(RenderingMode mode);

    // ─── Command list management ───
    nvrhi::CommandListHandle AcquireCommandList(bool bImmediatelyQueue = true);
    void ExecutePendingCommandLists();

    // Signal this event query once the command lists submitted by the current frame have executed, so
    // a consumer can poll it instead of calling waitForIdle() and stalling the CPU.
    void SignalEventAfterFrame(nvrhi::EventQueryHandle event) { m_EventsToSignal.push_back(std::move(event)); }

    // ─── Cluster traversal counters ───
    // --cluster-stats-frame hands one frame's counters to LogClusterCounters(), which stalls on purpose so the
    // values can be compared with the CPU cut. The panel path (the Cluster LOD section, or --cluster-debug 4)
    // instead copies every frame into a double-buffered staging buffer and reads it one frame later, so it never
    // stalls the frame it measures. One slot per bucket: 0 = opaque, 1 = masked, because both traverse.
    void RequestClusterCountersReadback(nvrhi::BufferHandle counters, nvrhi::CommandListHandle commandList,
                                        uint32_t bucketIndex, const char* bucketName, float focalPixels);
    void LogClusterCounters();

    void CopyClusterCountersForPanel(nvrhi::BufferHandle counters, nvrhi::CommandListHandle commandList, uint32_t bucketIndex);
    void PollClusterCounters();
    const srrhi::ClusterCounters& GetClusterCounters(uint32_t bucketIndex) const;
    bool ClusterCountersValid(uint32_t bucketIndex) const;

    // True only while the counters are actually on screen: the Cluster LOD section open and its debug view set
    // to "Traversal counters" (mode 4). Nothing is copied otherwise, so an idle panel costs nothing. Modes 1-3 of
    // that switch visualise clusters being drawn, which needs phase 2's mesh shader.
    bool IsClusterCountersLive() const { return m_bClusterCountersPanelOpen && Config::Get().m_ClusterDebugMode == 4; }
    void SetClusterCountersPanelOpen(bool bOpen) { m_bClusterCountersPanelOpen = bOpen; }

    // ─── Swapchain / backbuffer ───
    nvrhi::TextureHandle GetCurrentBackBufferTexture() const;
    void SaveBackBufferScreenshot();

    // ─── Binding sets & pipelines (cached) ───
    nvrhi::BindingLayoutHandle GetOrCreateBindingLayoutFromBindingSetDesc(const nvrhi::BindingSetDesc& setDesc, uint32_t registerSpace = 0);
    nvrhi::BindingLayoutHandle GetOrCreateBindlessLayout(const nvrhi::BindlessLayoutDesc& desc);
    nvrhi::GraphicsPipelineHandle GetOrCreateGraphicsPipeline(const nvrhi::GraphicsPipelineDesc& pipelineDesc, const nvrhi::FramebufferInfoEx& fbInfo);
    nvrhi::MeshletPipelineHandle GetOrCreateMeshletPipeline(const nvrhi::MeshletPipelineDesc& pipelineDesc, const nvrhi::FramebufferInfoEx& fbInfo);
    nvrhi::ComputePipelineHandle GetOrCreateComputePipeline(nvrhi::ShaderHandle shader, const nvrhi::BindingLayoutVector& bindingLayouts);

    // ─── Pass recording helpers ───

    void AddComputePass(const RenderPassParams& params);
    void AddFullScreenPass(const RenderPassParams& params);
    // Feeds `RenderGraph::ValidateActualAccess` from the binding sets, framebuffer and indirect arguments of a pass
    // helper call. No cost unless `--rendergraph-strict-access` is on.
    void ValidatePassAccess(const RenderPassParams& params) const;
    void GenerateMipsUsingSPD(nvrhi::TextureHandle texture, nvrhi::BufferHandle spdAtomicCounter, nvrhi::CommandListHandle commandList, const char* markerName, uint32_t reductionType);
    nvrhi::ShaderHandle GetShaderHandle(uint32_t shaderID) const;

    // ─── GPU stack initialisation ───

    // Used by Initialize(). Creates the RHI device + swapchain against the given
    // window, initialises the bindless heaps, loads shaders, and brings up
    // CommonResources. Returns false on any fatal failure.
    bool InitializeGPUStack(SDL_Window* window);

    // ─── Global bindless texture heap ───

    void InitializeStaticBindlessTextures();

    uint32_t RegisterTexture(nvrhi::TextureHandle texture) { return WriteBindlessItem(nvrhi::BindingSetItem::Texture_SRV(0, texture), "Texture_SRV"); }
    uint32_t RegisterTextureUAV(nvrhi::TextureHandle texture) { return WriteBindlessItem(nvrhi::BindingSetItem::Texture_UAV(0, texture), "Texture_UAV"); }
    uint32_t RegisterStructuredBufferSRV(nvrhi::BufferHandle buffer) { return WriteBindlessItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(0, buffer), "StructuredBuffer_SRV"); }
    uint32_t RegisterSamplerFeedbackTexture(nvrhi::SamplerFeedbackTextureHandle texture) { return WriteBindlessItem(nvrhi::BindingSetItem::SamplerFeedbackTexture_UAV(0, texture), "SamplerFeedbackTexture_UAV"); }
    void RegisterTextureAtIndex(uint32_t index, nvrhi::TextureHandle texture) { WriteBindlessItemAtIndex(index, nvrhi::BindingSetItem::Texture_SRV(index, texture), "Texture_SRV"); }
    void RegisterSamplerFeedbackTextureAtIndex(uint32_t index, nvrhi::SamplerFeedbackTextureHandle texture) { WriteBindlessItemAtIndex(index, nvrhi::BindingSetItem::SamplerFeedbackTexture_UAV(index, texture), "SamplerFeedbackTexture_UAV"); }

    nvrhi::DescriptorTableHandle GetStaticTextureDescriptorTable() const { return m_StaticTextureDescriptorTable; }
    nvrhi::BindingLayoutHandle GetStaticTextureBindingLayout() const { return m_StaticTextureBindingLayout; }

    // ─── Global bindless sampler heap ───

    void InitializeStaticBindlessSamplers();
    void RegisterSamplerAtIndex(uint32_t index, nvrhi::SamplerHandle sampler);
    nvrhi::DescriptorTableHandle GetStaticSamplerDescriptorTable() const { return m_StaticSamplerDescriptorTable; }
    nvrhi::BindingLayoutHandle GetStaticSamplerBindingLayout() const { return m_StaticSamplerBindingLayout; }

    // ─── Queries ───

    double GetFrameTimeMs() const { return m_FrameTime; }

    // Every top-level GPU scope of the last resolved frame added up: a renderer's dispatches are recorded with
    // that renderer as their group and already sit inside its own scope, so the empty-group entries are exactly
    // the outer scopes. One frame behind, like every other value the timer queries produce.
    float GetTotalGpuTimeMs() const;
    void SetCameraFromSceneCamera(const Scene::Camera& sceneCam);

    // Returns the swapchain extent (width, height) as a pair.
    std::pair<uint32_t, uint32_t> SwapchainSize();

    static MicroProfileThreadLogGpu*& GetGPULogForCurrentThread();

    static nvrhi::BindingSetDesc CreateBindingSetDesc(std::span<const srrhi::ResourceEntry> resources, uint32_t pushConstantBytes = 0);

    template<typename SrInput>
    static nvrhi::BindingSetDesc CreateBindingSetDesc(const SrInput& inputs) { return CreateBindingSetDesc(inputs.m_Resources, SrInput::PushConstantBytes); }

    // ─── Texture streaming ───

    // True when sampler feedback can be used: the device supports it AND it was not
    // disabled with --disable-sampler-feedback. When false no sampler feedback texture
    // is created or resolved, and streaming synthesises an all-zero feedback map
    // ("finest mip required everywhere") instead of reading one back from the GPU.
    //
    // The reference path tracer never schedules the pass that writes feedback, so in that mode the map would
    // stay empty and every tiled texture would stall at its coarsest resident mip - a lamp's emissive map
    // reads black. Asking for the finest mip everywhere is the same fallback an unsupported device takes.
    bool IsSamplerFeedbackEnabled() const
    {
        return m_bSamplerFeedbackEnabled && m_Mode != RenderingMode::ReferencePathTracer;
    }

    // Initialise the FeedbackManager after scene load.
    void InitStreaming();
    // Shutdown streaming resources.
    void ShutdownStreaming();
    // Pre-render streaming update: flush async uploads, BeginFrame, tile submit, UpdateTileMappings.
    // Call BEFORE ScheduleAndRunAllRenderers().
    void UpdateStreamingPreRender(nvrhi::CommandListHandle cmd);
    // Post-render streaming update: ResolveFeedback + EndFrame.
    // Call AFTER ScheduleAndRunAllRenderers() so the GBuffer pass has written sampler feedback.
    void UpdateStreamingPostRender();

    // ─── Shader loading & pipeline hashing (internal) ───

    void HashPipelineCommonState(size_t& h, const nvrhi::RenderState&, const nvrhi::FramebufferInfoEx&, const nvrhi::BindingLayoutVector&);
    void LoadShaders();
    void UnloadShaders();
    void ReloadShaders();

    // ========================================================================
    // State
    // ========================================================================

    // ─── Window, device & swapchain ───

    SDL_Window* m_Window = nullptr;
    // Owns the nvrhi device, and therefore the Context every GPU resource holds a raw reference to.
    // Declared before every other member so it is destroyed last: members are destroyed in reverse
    // declaration order, so all GPU resources in this object die while the device is still alive.
    // Nothing below may be declared before m_RHI.
    std::unique_ptr<GraphicRHI> m_RHI;

    // DirectStorage context; destroyed before m_RHI so its queues release before the D3D12 device.
    DirectStorage m_DirectStorage;

    // Shared GPU resources (samplers, default textures, the unit-sphere mesh and its BLAS). Owned here
    // rather than in a function-local static: a static is destroyed at process exit, i.e. after
    // m_RHI has taken the device down, and its handles would then release against a dead Context.
    CommonResources m_CommonResources;

    uint32_t m_AcquiredSwapchainImageIdx = 0;
    uint32_t m_SwapChainImageIdx = 0;

    // ─── Render graph ───
    RenderGraph m_RenderGraph;

    // Shader handles — indexed by ShaderID:: constants, populated by LoadShaders()
    nvrhi::ShaderHandle m_ShaderHandles[ShaderID::COUNT]{};

    // ─── Editor UI ───
    ImGuiLayer m_ImGuiLayer;

    // ─── Scene ───
    Scene m_Scene;

    // Camera state persistence (periodic save + restore on load)
    CameraStateManager m_CameraStateManager;

    // ─── Render passes ───
    std::vector<std::shared_ptr<IRenderer>> m_Renderers;

    // ─── Frame statistics & profiling ───
    // Whole loop iteration, including the frame-rate sleep; follows the GPU when it is the bottleneck.
    double m_FrameTime = 0.0;
    // m_FrameTime without the GPU stall that the frame waits for (the graph-memory fence with frame
    // pipelining, waitForIdle in ExecutePendingCommandLists without it). Recording and command list
    // submission stay included, so this is the CPU cost of the frame.
    double m_CpuTime   = 0.0;
    double m_FPS       = 0.0;
    uint32_t m_TargetFPS = 200;
    nvrhi::PipelineStatistics m_SelectedBasePassPipelineStatistics;
    int m_SelectedRendererIndexForPipelineStatistics = -1;
    uint32_t m_FrameNumber = 0;

    int m_SelectedNodeIndex = -1;

    // Culling options
    bool m_EnableFrustumCulling = true;
    bool m_EnableConeCulling = false;
    bool m_FreezeCullingCamera = false;
    bool m_EnableOcclusionCulling = true;

    // Rendering mode
    RenderingMode m_Mode = RenderingMode::Normal;

    // The compute software raster writes ids too, so it rides on its own switch and a non-zero size threshold. The
    // panel's checkbox owns it at runtime; --compute-raster sets its start value.
    bool m_bComputeRaster = false;
    bool IsComputeRasterActive() const
    {
        return m_bComputeRaster && Config::Get().m_ComputeRasterPixels > 0.0f;
    }

    // Set by RequestClusterCountersReadback() on the stats frame, consumed by LogClusterCounters().
    static constexpr uint32_t kClusterCounterReadbackBuffers = 2;
    struct ClusterCountersReadback
    {
        // --cluster-stats-frame: one copy, read back after a wait-for-idle.
        nvrhi::BufferHandle m_Staging;
        const char* m_BucketName = nullptr;
        float m_FocalPixels = 0.0f;

        // Panel path: copied every frame while live, read one frame behind once its event has fired.
        nvrhi::BufferHandle m_PanelStaging[kClusterCounterReadbackBuffers];
        nvrhi::EventQueryHandle m_PanelEvent[kClusterCounterReadbackBuffers];
        srrhi::ClusterCounters m_Latest = {};
        bool m_bHasLatest = false;
    };
    ClusterCountersReadback m_ClusterCountersReadback[Scene::kClusterBucketCount];
    bool m_bClusterCountersPanelOpen = false;
    int m_ForcedTextureMip = -1; // -1 = auto, 0-15 = forced mip level
    bool m_EnableAnimations = true;
    bool m_EnableRTShadows = true;
    uint32_t m_PathTracerMaxBounces = 8;

    float m_AdaptationSpeed = 5.0f;
    bool m_EnableAutoExposure = true;

    bool m_EnableBloom = true;
    float m_BloomIntensity = 0.005f;

    // ReSTIR DI settings
    bool m_EnableReSTIRDI = true;
    bool m_EnableReSTIRDenoising = true;

    // Indirect lighting technique (mutually exclusive: 0=None, 1=RestirGI, 2=SHARC, 3=RestirGI+SHARC)
    uint32_t m_IndirectLightingTechnique = 3;

    // SHARC debug overlay (SHARCDebugMode enum value; 0 = off)
    uint32_t m_SHARCDebugMode = 0;

    // Bloom shaping parameters
    float m_BloomKnee = 0.1f;
    // Scene luminance below this blooms not at all. The emitters in Bistro are hundreds of times brighter than
    // the room around them, so with no threshold one lamp smears over the whole frame.
    float m_BloomThreshold = 1.0f;
    float m_UpsampleRadius = 0.85f;

    bool m_bTAAEnabled = true;
    bool m_bTAADebugView = false;
    float m_TAASharpness = 0.0f;
    float m_PrevFrameExposure = 1.0f; // Previous frame's exposure multiplier (readback from GPU)

    // Opacity micromaps (OMM): baked per primitive per LOD, attached to the BLAS.
    bool m_bOmmSupported = false;        // Device capability, set during Initialize
    bool m_bEnableOmm = false;           // User toggle; off rebuilds the BLASes without the micromap linkage
    bool m_bOmmRebuildRequested = false; // Set by the panel, serviced by the frame loop
    int  m_OmmDebugMode = 0;             // 0 = off, 1 = texel classification, 2 = micromap grid, 3 = candidate heatmap
    bool m_bOmmShowOnlyMixed = false;    // classification view: draw mixed texels only
    bool m_bOmmDebugDirty = true;        // set by the panel, serviced by UpdateOmmDebugTexture
    OmmDebugTexelStats m_OmmDebugStats;  // classification of the selected primitive, read by the panel
    nvrhi::TextureHandle m_OmmDebugTexture; // RGBA8 view of m_OmmDebugStats, sampled by the debug pass

    // RenderDoc in-app capture: the panel requests one, the frame loop brackets the next frame with it, and
    // the newest written path is reported back in the panel.
    bool m_bRenderDocCaptureRequested = false;
    std::string m_RenderDocLastCapturePath;

    // PIX takes a capture through its own capturer module rather than an injected tool, so the bracket is
    // PIXBeginCapture2/PIXEndCapture around one frame (see PixCapture.h).
    bool m_bPixCaptureRequested = false;
    std::string m_PixLastCapturePath;

    // Environment Lighting settings
    bool m_EnableSky = true;

    // Effective sampler feedback state — see IsSamplerFeedbackEnabled().
    bool m_bSamplerFeedbackEnabled = false;

    std::unique_ptr<nvfeedback::FeedbackManager> m_FeedbackManager;

    // Cluster group streaming (docs/cluster-lod-implementation-plan.md phase 5). Created by the scene load, since
    // the arena and the residency table are sized by the cooked cluster data.
    std::unique_ptr<GeometryStreaming> m_GeometryStreaming;

    // The cooked file the cluster group blobs stream from, and the per-group ranges that locate them. Filled by
    // SceneCache during the scene load; GeometryStreaming maps the file and takes the table.
    ClusterLod::BlobFile m_ClusterBlobFile;

    // The cap both streaming systems budget against: the texture tile heaps and the cluster group arena. It is the
    // OS's VRAM budget for this application unless --stream-budget or the "Streaming VRAM" slider overrides it.
    uint64_t m_StreamingBudgetMB = 0;
    uint64_t GetStreamingBudgetBytes() const { return m_StreamingBudgetMB * 1024ull * 1024ull; }

    // The tile heaps' share of that cap: everything the cluster arena does not reserve. Geometry is served first
    // because its reservation is fixed when the scene loads, while tile heaps are allocated on demand and can
    // therefore give memory back if the arena grows (a raised budget or a bigger scene).
    uint64_t GetTileStreamingBudgetBytes() const;

    std::unique_ptr<nvfeedback::AsyncTileIO> m_AsyncTileIO; // Async tile I/O thread pool

    // Tile requests that exceeded the per-frame budget (kMaxTilesPerFrame) and were
    // deferred to the next frame.  Drained before new requests each frame.
    std::vector<nvfeedback::FeedbackTextureUpdate> m_PendingTileRequests;

    struct PendingDirectStorageTileBatch
    {
        struct TileRef
        {
            uint32_t m_TextureIdx = UINT32_MAX;
            uint32_t m_TileIndex = 0;
        };

        uint32_t m_BatchId = 0;
        std::vector<TileRef> m_Tiles;
    };
    std::vector<PendingDirectStorageTileBatch> m_PendingDirectStorageTileBatches;

    void PollDirectStorageTileBatches();
    void SubmitAsyncTileRequest(uint32_t textureIdx, uint32_t tileIndex, bool bRegisterWrites);

    // Count of tile indices actually submitted to AsyncTileIO or DirectStorage this frame (for UI/debug).
    uint32_t m_TilesSubmittedThisFrame = 0;

    uint64_t m_DirectStorageTileRequestsSubmitted = 0;
    uint32_t m_DirectStorageTileBatchesSubmitted = 0;
    uint64_t m_DirectStorageTileFallbackCount = 0;

    int m_TileResidencyDebugTextureIdx = -1; // -1 = disabled, 0..N = selected feedback texture index

    // ─── Command list pool ───

    std::vector<nvrhi::CommandListHandle> m_CommandListFreeList;
    std::vector<nvrhi::CommandListHandle> m_PendingCommandLists;
    std::vector<nvrhi::CommandListHandle> m_InFlightCommandLists;

    // ─── Frame pipelining ───

    // One entry per frame in flight; must match RenderGraph::kFrameSetCount, since each slot owns one set
    // of graph transient heaps and one swapchain back buffer.
    static constexpr uint32_t kFramesInFlight = RenderGraph::kFrameSetCount;

    struct FrameSubmission
    {
        nvrhi::EventQueryHandle m_Event;   // signalled after this frame's command lists execute
        uint64_t m_Frame = 0;              // m_FrameNumber of the submission
        bool m_bPending = false;           // the event has not been waited on yet
    };
    FrameSubmission m_FrameSubmissions[kFramesInFlight];

    // Newest frame whose submission is known to have completed (valid when m_bHasCompletedFrame).
    uint64_t m_LastCompletedFrame = 0;
    bool m_bHasCompletedFrame = false;
    bool m_bLoggedSwapchainParityMismatch = false;

    // Waits for the submission that last used this frame's graph heap set (and back buffer) before the
    // render graph allocates, and resolves GPU timers for the frames that completed. No-op when frame
    // pipelining is off; ExecutePendingCommandLists then waits for idle before submitting instead.
    void WaitForGraphMemoryFrame();

    // Event queries to signal once this frame's command lists have executed (see SignalEventAfterFrame)
    std::vector<nvrhi::EventQueryHandle> m_EventsToSignal;

    // ─── Pipeline & binding-layout caches ───

    std::mutex m_CacheMutex;
    std::unordered_map<size_t, nvrhi::BindingLayoutHandle> m_BindingLayoutCache;
    std::unordered_map<size_t, nvrhi::GraphicsPipelineHandle> m_GraphicsPipelineCache;
    std::unordered_map<size_t, nvrhi::MeshletPipelineHandle> m_MeshletPipelineCache;
    std::unordered_map<size_t, nvrhi::ComputePipelineHandle> m_ComputePipelineCache;

    // ─── Bindless heap state ───

    // Texture heap: STATIC_* slots first, dynamically allocated indices after them.
    nvrhi::DescriptorTableHandle m_StaticTextureDescriptorTable;
    nvrhi::BindingLayoutHandle m_StaticTextureBindingLayout;
    uint32_t m_NextTextureIndex = srrhi::CommonConsts::DEFAULT_TEXTURE_COUNT;

    // Sampler heap
    nvrhi::DescriptorTableHandle m_StaticSamplerDescriptorTable;
    nvrhi::BindingLayoutHandle m_StaticSamplerBindingLayout;
    // Slots RegisterSamplerAtIndex has written; everything else is filled with the default sampler so the
    // shader-visible heap holds no uninitialised descriptors.
    std::unordered_set<uint32_t> m_RegisteredSamplerIndices;

    // ─── GPU timing ───

    nvrhi::TimerQueryHandle m_GPUQueries[2];

    // One timer query per GPU scope the frame records; the Profiler panel's GPU column reads it.
    GpuPassTimers m_GpuPassTimers;

    // ─── Runtime flags ───

    bool m_Running = true;
    bool m_RequestedShaderReload = false;

private:
    // ─── Bindless heap internals ───

    // WaitForIdle time of the last ExecutePendingCommandLists call, subtracted to form m_CpuTime.
    double m_ExecuteWaitTime = 0.0;

    // Allocate an index, write a BindingSetItem to the global descriptor table, return index (UINT32_MAX on failure).
    uint32_t WriteBindlessItem(const nvrhi::BindingSetItem& item, const char* label);
    // Fills the slots of the two bindless tables that no registration wrote with a valid default descriptor.
    void FillUnusedBindlessSlots();
    // Rebuilds the OMM debug classification texture when the panel changed the selected primitive or mip.
    void UpdateOmmDebugTexture();
    // Write a BindingSetItem at a known index; the table must already exist.
    void WriteBindlessItemAtIndex(uint32_t index, const nvrhi::BindingSetItem& item, const char* label);
};

// Mirrors SDL_Log to output.txt next to the executable (implemented in Renderer.cpp). The app's entry point
// lives in AppMain.cpp, so it calls this by name.
void InstallOutputLog();

// Global accessor for the Renderer singleton.
#define g_Renderer Renderer::GetInstance()

// ============================================================================
// RAII helpers
// ============================================================================

// Opens a debug marker on construction and holds the command list for the scope;
// releases the list back to the renderer on destruction.
class ScopedCommandList
{
public:
    ScopedCommandList(const nvrhi::CommandListHandle& commandList, std::string_view markerName = "");
    ~ScopedCommandList();

    const nvrhi::CommandListHandle& operator->() const { return m_CommandList; }
    operator nvrhi::ICommandList*() const { return m_CommandList.Get(); }
    operator const nvrhi::CommandListHandle& () const { return m_CommandList; }

private:
    const nvrhi::CommandListHandle& m_CommandList;
    std::string m_MarkerName;
    bool m_HasMarker;
};

// Opens a MicroProfile GPU timer scope on construction, closes it on destruction, and times the same range
// with a nvrhi timer query for the Profiler panel's GPU column.
class ScopedGpuProfile
{
public:
    ScopedGpuProfile(std::string_view name, const nvrhi::CommandListHandle& commandList);
    ~ScopedGpuProfile();

    ScopedGpuProfile(const ScopedGpuProfile&) = delete;
    ScopedGpuProfile& operator=(const ScopedGpuProfile&) = delete;

private:
    static std::string_view BuildMicroProfileName(std::string_view name);

    nvrhi::utils::ScopedMarker m_Marker;
    MicroProfileToken m_Token = MICROPROFILE_INVALID_TOKEN;
    MicroProfileScopeGpuHandler m_Scope;
    nvrhi::ICommandList* m_CommandList = nullptr;
    nvrhi::ITimerQuery* m_TimerQuery = nullptr;   // null when this scope got no query
};

// Usage: PROFILE_GPU_SCOPED("Pass name", commandList);
#define PROFILE_GPU_SCOPED(NAME, CMDLIST) ScopedGpuProfile GENERATE_UNIQUE_VARIABLE(scopedGpuProfile){ NAME, CMDLIST };