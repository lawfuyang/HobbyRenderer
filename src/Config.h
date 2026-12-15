#pragma once

// Which ambient-occlusion solution scales the indirect diffuse. Both produce the same single-channel
// attachment, so the consumers do not care which one ran.
enum class AOTechnique : uint32_t
{
    RTAO = 0,   // inline ray queries against the TLAS, temporally denoised
    CORTAO = 1  // screen-space circular occluders, no TLAS, filtered by TAA
};

struct Config
{
    // Graphics settings
    bool m_EnableValidation = false;
    bool m_EnableGPUAssistedValidation = false;
    // Path to a scene to load (empty = none)
    std::string m_ScenePath = "";

    // --help printed the list; the application exits before the renderer starts.
    bool m_bShowHelp = false;

    bool ExecutePerPass = false;
    bool ExecutePerPassAndWait = false;

    // Enable render graph aliasing
    bool m_EnableRenderGraphAliasing = true;

    // Allow the CPU to record frame N+1 while the GPU still executes frame N. The render graph keeps
    // separate transient heap sets per frame in flight, so this costs one extra set of transient
    // memory. --no-frame-pipelining restores the fully serialized submission.
    bool m_EnableFramePipelining = true;
    // Let the render graph place the barriers of the transients it allocates (--rendergraph-own-barriers) instead of
    // letting each descriptor's `initialState` round-trip through every command list.
    bool m_bOwnRenderGraphBarriers = false;

    // Disable sampler feedback entirely. Needed under tools that do not implement
    // it (e.g. RenderDoc 1.46). Texture streaming then falls back to requesting
    // the most detailed mip of every texture instead of the observed mips.
    bool m_DisableSamplerFeedback = false;

    // Opacity micromaps are opt-in: every measurement in this renderer had the masks costing more GPU time than
    // the alpha test they replace, and the shadow silhouette still drifted at deep subdivision. The panel toggle
    // does the same thing at runtime, but A/B runs have no way to press it.
    bool m_EnableOmm = false;

    // Opacity micromap bake overrides. 0 keeps OmmBakeParams' own default; the subdivision level and the
    // micro-triangle edge target decide how closely the masks follow a texel-level alpha silhouette, so runs
    // that compare shadow edges need to vary them without a rebuild.
    uint32_t m_OmmMaxLevel = 0;      // 0 = default, else 1..12
    float m_OmmTargetEdge = 0.0f;    // 0 = default, else texels per micro-triangle edge

    // Dumps the cooked cluster LOD of every primitive (clusters, groups, levels, triangles and worst error per
    // level, plus the phase 0 DAG and cut checks) once the scene is loaded.
    bool m_bClusterStats = false;
    // Frame on which --cluster-stats prints the GPU cluster counters. -1 = never.
    int m_ClusterStatsFrame = -1;

    // Cluster traversal (phase 1). The values mirror the ImGui controls so a capture run can be scripted.
    float m_ClusterPixelError = 1.0f;
    int m_ClusterForcedLOD = -1;      // -1 = from the metric, >= 0 = one level for every instance
    int m_ClusterMaxClusters = 0;     // 0 = no clamp; each bucket's buffers are sized by its own worst case
    bool m_ClusterDisableCulling = false;
    uint32_t m_ClusterDebugMode = 0;
    bool m_ClusterFreezeCulling = false;
    bool m_ClusterTwoPass = false;
    // Discrete LOD (phase 6): an instance whose cut fits a single LOD level is seeded at that level's node and
    // drawn whole, and ray tracing is patched with the per-mesh LOD that matches it. Off = the continuous cut, i.e.
    // the pre-phase-6 image, for an A/B.
    bool m_ClusterDiscreteLod = true;

    // The VRAM budget both streaming systems spend: the texture tile heaps and the cluster group arena. 0 means
    // "whatever the OS says this application may use", which is the panel slider's default too.
    uint64_t m_StreamingBudgetMiB = 0;
    // DirectStorage runtime toggle; --no-directstorage uses the existing mapped I/O paths.
    bool m_bEnableDirectStorage = true;
    // Staging buffer size passed to IDStorageFactory::SetStagingBufferSize; 0 = the runtime default.
    uint32_t m_DirectStorageStagingMiB = 32;
    // DirectStorage queue capacity; the runtime accepts 128..8192 entries.
    uint32_t m_DirectStorageQueueCapacity = 2048;
    // Frames a resident group may go untouched before the age filter asks for it back.
    uint32_t m_ClusterStreamAgeThreshold = 16;
    // Bytes of group blobs copied out of the cooked file per frame. Bounds disk/PCIe bandwidth and the load
    // ring's stall; 0 = only the per-frame group cap applies.
    uint32_t m_ClusterLoadBytesPerFrame = 16u * 1024u * 1024u;
    // VRAM a scene's ray-tracing footprint (vertices + indices + BLAS) may use before every RT feature is turned
    // off for it. 0 = the GPU's streaming budget. `--rt-max-scene-mb` exists to force the oversized path.
    uint32_t m_RayTracingBudgetMiB = 0;
    // Streamed import: cook one primitive at a time and flush each to a part file, so a scene whose decoded glTF
    // does not fit in RAM can still be imported (docs/cluster-lod-upstream-review-2026-11-23.md §22).
    // The load sets this itself from the scene's own buffer sizes (SceneLoader::ApplyStreamImportPolicy), so a
    // scene that cannot be cooked in memory never tries to be; --stream-import pins the choice either way.
    bool m_bStreamImport = false;
    // -1 = decide from the scene's size, 0 = never stream, 1 = always stream. Set by --stream-import.
    int m_StreamImportPolicy = -1;
    // Streamed import stops after this many primitives (0 = all), for a first look at a huge scene.
    uint32_t m_ImportPrimitiveLimit = 0;
    // A primitive with more triangles than this is split into independent parts that are cooked and streamed on
    // their own. The cluster build's dedup, level-0 clusterisation and partition are serial within a part, so
    // splitting a huge primitive is what lets those phases use every core (report §22.4). 0 = never split.
    uint32_t m_SplitPrimitiveTriangles = 2000000;
    // Prints the streaming residency stats on this frame. -1 = never.
    int m_ClusterStreamStatsFrame = -1;

    // Compute software raster for sub-pixel clusters: the cull routes clusters whose projected half-extent is at
    // most m_ComputeRasterPixels into a list of their own, a compute kernel finds the samples each of their
    // triangles covers, and one indirect point draw replays those samples through the hardware depth test. Needs
    // the visibility buffer, because the ids it produces are what the resolve decodes.
    //
    // It works and it is correct (animals: 78 % of clusters routed, 1 pixel of 2,073,600 differs), but it loses:
    // +5.7 % GPU time at a 2 px threshold and +15 % at 8 px, a wash (-0.4 %) on Bistro. The saving it exists for is
    // helper-lane waste, and the id pass has almost none to waste - its pixel shader is one `uint` store, 31 M of
    // Bistro's 8,192 M instructions - while the pass costs a dispatch, a barrier and a per-sample atomic. Software
    // rasterisation only pays once the raster shades materials itself; here that work is in the resolve. Kept as a
    // measured control, not as a candidate for the default.
    bool m_bComputeRaster = false;
    // Projected half-extent in pixels at or below which a cluster goes to the compute path. 0 disables the split and
    // leaves every cluster on the mesh shader.
    float m_ComputeRasterPixels = 2.0f;

    // TAA is on by default; a pixel-exact A/B needs it off, and the panel was the only way to turn it off.
    bool m_bNoTAA = false;

    // srrhi::CommonConsts::DEBUG_MODE_*: the base pass' debug visualisation. Lighting noise hides a G-buffer
    // difference, so an exactness A/B compares one of these views instead of the composite.
    int m_DebugMode = 0;

    // Ray-traced sun shadows are the noisiest part of the composite; an A/B that isolates the draw path turns
    // them off (the panel toggle does the same at runtime).
    bool m_bNoRTShadows = false;

    // ReSTIR DI off: the sun shadow then comes from the deferred pass' own single shadow ray (hard shadows)
    // instead of the RTXDI chain, which is the path an OMM A/B compares on both sides.
    bool m_bNoReSTIRDI = false;

    // Ambient occlusion: a scalar ambient coefficient multiplied into the indirect diffuse. On by default
    // with CORTAO, which needs no TLAS; the AO panel and Debug Mode 14 expose the buffers. The technique
    // selects which pass writes the attachment.
    bool m_bEnableAO = true;
    AOTechnique m_AOTechnique = AOTechnique::CORTAO;
    // How strongly the AO attachment attenuates indirect light: 0 leaves it untouched, 1 is the buffer as
    // computed, above 1 exaggerates it (a multiple of the buffer's own occlusion, clamped). Shared by both
    // techniques, and the only artistic knob AO gets — it scales occlusion, never direct light, because AO
    // is a property of the ambient/indirect term. 2 doubles the darkening, which is what makes the effect
    // read against the direct term that dominates the lit frame.
    float m_AOStrength = 2.0f;

    // RTAO (inline ray queries): resolution, rays, denoiser and its sub-view.
    // AO resolution divisor: 1 = full res, 2 = half, 4 = quarter. A coarser buffer trades contact-detail
    // sharpness for tracing cost, which the upsample hides most of.
    int m_RTAOResScale = 1;
    // Rays per AO pixel per frame; the denoiser exists to make 1 sufficient.
    int m_RTAOSpp = 1;
    // Longest AO ray in world units. Past this distance a miss counts as unoccluded.
    float m_RTAORayLength = 10.0f;
    // Run the temporal reprojection and spatial filters; off shows the raw 1 spp estimate for a noise A/B.
    bool m_bRTAODenoise = true;
    // Trace every other pixel and reconstruct the rest from the neighbours, halving ray cost.
    bool m_bRTAOCheckerboard = false;
    // Alpha-aware traversal: do not count alpha-masked or blended geometry as an occluder.
    bool m_bRTAOQuality = false;
    // Effective-sample cap the temporal history saturates at; higher is steadier but slower to react.
    int m_RTAOMaxTspp = 33;
    // A-trous spatial filter iterations (0 = temporal blend only). More iterations widen the filter support.
    int m_RTAOSpatialIterations = 3;
    // RTAO sub-view: 0 off, 1..9 selects the buffer shown when the global Debug Mode is RTAO.
    int m_RTAODebugView = 0;

    // CORTAO (screen-space circular occluders): quality, radius and prefilter.
    // Quality/performance trade-off: samples per pixel. Shader permutations exist for 4, 8, 16 and 32.
    int m_CortaoSamples = 16;
    // Largest world-space occluder radius, in world units.
    float m_CortaoRadius = 1.0f;
    // Largest screen-space radius as a fraction of the frame height (0.1-0.25 recommended).
    float m_CortaoScreenRadiusRatio = 0.2f;
    // Sparse bilateral prefilter before TAA; off shows the raw estimate (noisy, for an A/B).
    bool m_bCortaoFilter = true;

    // A sub-view implies the pass and the global debug view, and disabling the pass ends its own view, so the
    // command line and the panel cannot disagree about what is shown.
    void SetRTAODebugView(int view);
    void SetAOEnabled(bool bEnabled)
    {
        m_bEnableAO = bEnabled;
        if (!bEnabled)
            SetRTAODebugView(0);
    }

    // Auto exposure off: the adaptation history makes two runs of the SAME configuration differ by ~0.6/255 on
    // mean, which is larger than the shadow difference an exactness A/B is looking for.
    bool m_bNoAutoExposure = false;

    // The raster path's LOD override: -1 = automatic. The cluster cut has its own level, so this chooses the LOD a
    // forward-drawn (transparent) instance uses.
    int m_ForcedLOD = -1;

    // Linked-list OIT for the transparent bucket (the only technique).
    int m_OitLayers = 8;     // per-pixel fragment cap
    int m_OitPoolMiB = 128;  // node-pool budget (MiB)

    // Opens the Phase 5 texel-classification view on this primitive index (0 = the first primitive). The panel
    // exposes the same controls; this exists so a screenshot run can be scripted.
    int m_OmmDebugPrimitive = -1;    // -1 = view closed
    int m_OmmDebugMip = 0;

    // Writes the classification of every mip of this primitive's alpha texture to bin/omm_class_p<N>_mip<M>.png
    // and skips the view. Used to check a mip chain for a per-level drift.
    int m_OmmDumpMipsPrimitive = -1;

    // RenderDoc in-app capture (see RenderDocCapture.h). The DLL has to be loaded before the D3D12 device
    // is created, so this is a start-up decision rather than a runtime toggle.
    bool m_bRenderDoc = false;
    std::string m_RenderDocDllPath = ""; // empty = the usual locations (exe directory, then Program Files)
    int m_RenderDocCaptureFrame = -1;     // capture this frame number, then exit; -1 = never

    // Write bin/screenshot.jpg on this frame number and stop; -1 = never. Comparison runs use it so an A/B
    // pair does not depend on somebody pressing the screenshot key at the right moment.
    int m_ScreenshotFrame = -1;

    // PIX in-app capture (see PixCapture.h). The capturer module is loaded at start-up, and a capture of one
    // frame is taken with PIXBeginCapture2/PIXEndCapture rather than from the PIX UI.
    bool m_bPix = false;
    std::string m_PixCapturerDllPath = ""; // empty = exe directory, then the newest PIX installation
    std::string m_PixCaptureDir = "";      // empty = bin/captures/<scene stem>
    int m_PixCaptureFrame = -1;            // capture this frame number, then exit; -1 = never
    // Capture the scene load instead of a frame: the micromap and acceleration structure builds happen there,
    // so this is the only capture that contains the OMM builds and the geometries that link them.
    bool m_bPixCaptureLoad = false;

    // Rotate the view by this many degrees per second. Streaming and shadow problems that only appear while the
    // camera moves need a scripted camera to be reproducible.
    float m_CameraSpinDegreesPerSecond = 0.0f;

    // ReSTIR quality preset: 0 = Balanced (the FullSample's "Medium"), 1 = HighPerformance
    // (its "Fast"), 2 = HighQuality (its "Ultra"). Selected with --restir-preset.
    int m_ReSTIRPreset = 0;

    // ReSTIR checkerboard override: -1 = the quality preset decides (Balanced and HighPerformance
    // enable it, HighQuality does not), 0 = force off, 1 = force on. Selected with --restir-checkerboard.
    int m_ReSTIRCheckerboard = -1;

    // Vertical field of view in degrees, overriding the scene camera's own value; 0 = use the scene's.
    // A comparison against another renderer needs the same projection on both sides, and nothing else in the
    // pipeline can move this: the value otherwise comes from the glTF camera.
    float m_FovDegrees = 0.0f;

    // Draw no ImGui windows. A screenshot shows the backbuffer as it was presented, so the panel of the frame
    // before sits in the pixels; an A/B image pair cannot carry that.
    bool m_bHideUI = false;

    // Bias on the auto-exposure, in stops, positive = brighter. Two renderers adapt the eye differently, so a
    // comparison has to put both at the same brightness before the differences underneath it can be read.
    float m_ExposureCompensationStops = 0.0f;

    // Pass ablations. Measuring which pass owns a difference means rendering without it, and the panel is not
    // reachable from a scripted run.
    bool m_bNoIndirect = false; // indirect lighting off (RTXDI/Deferred read no indirect)
    bool m_bNoDenoise = false;  // NRD REBLUR off
    bool m_bNoSky = false;      // sky drawn as black, and no sky ambient in the deferred shader

    // Sharpening applied by the TAA resolve, 0..1. The sample's resolve leaves more high-frequency detail than
    // an unsharpened resolve does, and this is the knob that closes that gap.
    float m_TaaSharpness = -1.0f; // < 0 = leave the renderer's default

    // Log one line per frame slower than this, with the streaming and VRAM state that frame saw, so a hitch can
    // be attributed to a subsystem after the fact. 0 = off.
    float m_HitchLogThresholdMs = 0.0f;

    // Write profiler_dump.html and stop on the first frame slower than this. The dump is what says which pass
    // absorbed the spike, and a hitch is far too rare to catch by hand. 0 = off.
    float m_HitchDumpThresholdMs = 0.0f;

    // Frame pacer, in frames per second. The loop sleeps to hit it, so a CPU-bound frame shows a sleep bar and a
    // GPU that sits idle half the frame: how fast the CPU can submit cannot be measured while it is paced.
    // 0 = uncapped.
    uint32_t m_TargetFPS = 200;

    // Write the render graph's Markdown export after this frame. Two runs dumped on the same frame must produce
    // byte-identical files; that is how a change is shown to be layout-neutral. -1 = off.
    int m_RenderGraphDumpFrame = -1;

    // Render graph access checking: compare what a pass actually binds against what it declared in Setup, and
    // assert on a binding the graph never learned about. Off by default — it is the audit that a new pass, or a
    // change to an existing one, is run under.
    bool m_bStrictRenderGraphAccess = false;

    // Rebuild the transient layout from scratch once, so a fresh placement can be compared with the sticky one.
    bool m_bRelayout = false;

    // Index into the loaded scene's glTF cameras, applied after the saved camera state. -1 = keep the saved view.
    // Scenes with several cameras otherwise need the panel to see anything but the first.
    int m_CameraIndex = -1;

    // Add more configuration options here as needed
    // int renderWidth = 1920;
    // int renderHeight = 1080;
    // float renderScale = 1.0f;

    static Config& Get() { return s_Instance; }
    static void ParseCommandLine(int argc, char* argv[]);

private:
    static Config s_Instance;
};

inline Config Config::s_Instance{};
