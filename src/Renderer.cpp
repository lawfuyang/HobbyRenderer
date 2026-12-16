#include "Renderer.h"
#include "Utilities.h"
#include "TaskExecutor.h"
#include "Config.h"
#include "ClusterLodScene.h"
#include "CommonResources.h"
#include "Omm/OmmSceneBaker.h"
#include "PixCapture.h"
#include "RenderDocCapture.h"
#include "SceneLoader.h"
#include "TextureLoader.h"
#include "Streaming/FeedbackTexture.h"

#include "shaders/srrhi/cpp/Cluster.h"

#include <ShaderMake/ShaderBlob.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../external/microprofile/stb/stb_image_write.h"

#define FFX_CPU
#define FFX_STATIC static
using FfxUInt32 = uint32_t;
using FfxInt32 = int32_t;
using FfxFloat32 = float;
using FfxUInt32x2 = uint32_t[2];
using FfxUInt32x4 = uint32_t[4];
#define ffxMax(a, b) std::max(a, b)
#define ffxMin(a, b) std::min(a, b)
#include "shaders/ffx_spd.h"

#include "shaders/srrhi/cpp/SPD.h"
#include "shaders/srrhi/cpp/SPD_Array.h"

namespace
{
    // ─── SDL_Log → output.txt ───────────────────────────────────────────────
    // The exe is a Windows GUI-subsystem app (add_executable(${PROJECT_NAME} WIN32)), so SDL_Log's
    // stderr output is invisible when it is launched outside a terminal. Every line is mirrored to
    // output.txt next to the .exe and still forwarded to the default output (terminal, debugger).
    //
    // A C FILE* rather than an SDL_IOStream: SDL3's Windows backend opens write handles with
    // exclusive sharing, which locks the file against every reader while the handle is held, while
    // fopen uses deny-none sharing, so the log stays readable (editor, Get-Content) while running.
    FILE* gs_OutputLogFile = nullptr;
    SDL_LogOutputFunction gs_DefaultLogFn = nullptr;
    void* gs_DefaultLogUserdata = nullptr;

    const char* LogPriorityLetter(SDL_LogPriority priority)
    {
        switch (priority)
        {
        case SDL_LOG_PRIORITY_VERBOSE:  return "V";
        case SDL_LOG_PRIORITY_DEBUG:    return "D";
        case SDL_LOG_PRIORITY_INFO:     return "I";
        case SDL_LOG_PRIORITY_WARN:     return "W";
        case SDL_LOG_PRIORITY_ERROR:    return "E";
        case SDL_LOG_PRIORITY_CRITICAL: return "C";
        default:                        return "?";
        }
    }

    void SDLCALL FileLogCallback(void* userdata, int category, SDL_LogPriority priority, const char* message)
    {
        (void)userdata;
        if (gs_OutputLogFile)
        {
            char line[8192];
            const int length = SDL_snprintf(line, sizeof(line), "[%s] %s\r\n", LogPriorityLetter(priority), message);
            if (length > 0)
            {
                fwrite(line, 1, static_cast<size_t>(length), gs_OutputLogFile);
                fflush(gs_OutputLogFile); // per line, so a crash still leaves the log behind
            }
        }

        // Forward to the previous/default output (terminal, debugger, ...).
        if (gs_DefaultLogFn)
        {
            gs_DefaultLogFn(gs_DefaultLogUserdata, category, priority, message);
        }
    }

    void InitSDL()
    {
        SDL_Log("[Init] Starting SDL initialization");
        if (!SDL_Init(SDL_INIT_VIDEO))
        {
            SDL_LOG_ASSERT_FAIL("SDL_Init failed", "SDL_Init failed: %s", SDL_GetError());
            return;
        }
        SDL_Log("[Init] SDL initialized");
    }

    SDL_Window* CreateWindowScaled()
    {
        int windowW = 0;
        int windowH = 0;
        ChooseWindowSize(&windowW, &windowH);

        SDL_Log("[Init] Creating window");
        SDL_Window* window = SDL_CreateWindow("Hobby Renderer", windowW, windowH, 0);
        if (!window)
        {
            SDL_LOG_ASSERT_FAIL("SDL_CreateWindow failed", "SDL_CreateWindow failed: %s", SDL_GetError());
            return nullptr;
        }

        SDL_Log("[Init] Window created (%dx%d)", windowW, windowH);
        return window;
    }
}

// Mirrors SDL_Log to output.txt next to the .exe (FileLogCallback above). A file-local name would tie this to
// Renderer.cpp, but the app's main() lives in AppMain.cpp, so the app has to be able to call it from there.
void InstallOutputLog()
{
    const char* basePath = SDL_GetBasePath();
    if (!basePath)
    {
        SDL_Log("[Log ] Could not resolve the exe folder: %s", SDL_GetError());
        return;
    }

    const std::filesystem::path path = std::filesystem::path(basePath) / "output.txt";
    gs_OutputLogFile = fopen(path.string().c_str(), "wb");
    if (!gs_OutputLogFile)
    {
        SDL_Log("[Log ] Could not open %s for log output", path.string().c_str());
        return;
    }

    SDL_GetLogOutputFunction(&gs_DefaultLogFn, &gs_DefaultLogUserdata);
    SDL_SetLogOutputFunction(FileLogCallback, nullptr);
    SDL_Log("[Log ] SDL_Log mirrored to %s", path.string().c_str());
}

void Renderer::LoadShaders()
{
    SDL_Log("[Init] Loading compiled shaders from ShaderID::ENTRIES metadata");

    const char* basePathCStr = SDL_GetBasePath();
    if (!basePathCStr)
    {
        SDL_Log("[Init] Failed to get base path");
        return;
    }
    const std::filesystem::path exeDir = basePathCStr;

    // Group shader IDs by their output binary file so each file is read once.
    std::unordered_map<std::string, std::vector<uint32_t>> fileToIDs;
    for (uint32_t id = 0; id < ShaderID::COUNT; ++id)
    {
        const std::string fullPath = (exeDir / ShaderID::ENTRIES[id].outputFile).generic_string();
        fileToIDs[fullPath].push_back(id);
    }

    constexpr std::string_view BLOB_SIGNATURE = "NVSP";
    size_t loadedCount = 0;

    for (const auto& [pathStr, ids] : fileToIDs)
    {
        MemoryMappedDataReader fileData{ std::string_view(pathStr) };
        if (!fileData.IsValid())
        {
            SDL_LOG_ASSERT_FAIL("Failed to map shader file", "Failed to map shader file: %s", pathStr.c_str());
            continue;
        }
        const void* binary = fileData.GetData();
        const size_t binarySize = fileData.GetSize();

        const bool bIsBlob = (binarySize >= BLOB_SIGNATURE.size()) &&
                             (std::memcmp(binary, BLOB_SIGNATURE.data(), BLOB_SIGNATURE.size()) == 0);

        SDL_Log("[Init] Shader file: %s (%zu bytes, %s)",
                pathStr.c_str(), binarySize, bIsBlob ? "blob" : "single");

        for (const uint32_t id : ids)
        {
            const ShaderID::ShaderEntry& entry = ShaderID::ENTRIES[id];

            nvrhi::ShaderDesc desc;
            desc.shaderType = entry.type;
            desc.entryName  = std::string(entry.entryPoint);
            desc.debugName  = pathStr;

            if (bIsBlob)
            {
                // Parse definesStr: "KEY1=VAL1,KEY2=VAL2" -> ShaderConstant array.
                // Use stable storage so char* pointers stay valid.
                struct Constant { std::string name, value; };
                std::vector<Constant> constants;

                const bool bHasDefines = strlen(entry.definesStr) > 0;
                if (bHasDefines)
                {
                    std::string_view remaining = entry.definesStr;
                    while (!remaining.empty())
                    {
                        const size_t comma = remaining.find(',');
                        const std::string_view token = remaining.substr(0, comma);
                        remaining = (comma == std::string_view::npos) ? "" : remaining.substr(comma + 1);

                        const size_t eq = token.find('=');
                        if (eq != std::string_view::npos)
                            constants.push_back({ std::string(token.substr(0, eq)), std::string(token.substr(eq + 1)) });
                    }
                }

                std::vector<ShaderMake::ShaderConstant> rawConstants;
                rawConstants.reserve(constants.size());
                for (const Constant& c : constants)
                    rawConstants.push_back({ c.name.c_str(), c.value.c_str() });

                const void* permutationBinary = nullptr;
                size_t      permutationSize   = 0;
                if (!ShaderMake::FindPermutationInBlob(
                        binary, binarySize,
                        rawConstants.data(), static_cast<uint32_t>(rawConstants.size()),
                        &permutationBinary, &permutationSize))
                {
                    const std::string errorMsg = ShaderMake::FormatShaderNotFoundMessage(
                        binary, binarySize,
                        rawConstants.data(), static_cast<uint32_t>(rawConstants.size()));
                    SDL_LOG_ASSERT_FAIL("Failed to find shader permutation in blob",
                        "Failed to find shader permutation in blob: %s\n%s",
                        pathStr.c_str(), errorMsg.c_str());
                    continue;
                }

                m_ShaderHandles[id] = m_RHI->m_NvrhiDevice->createShader(desc, permutationBinary, permutationSize);
            }
            else
            {
                m_ShaderHandles[id] = m_RHI->m_NvrhiDevice->createShader(desc, binary, binarySize);
            }

            if (!m_ShaderHandles[id])
            {
                SDL_LOG_ASSERT_FAIL("Failed to create shader handle",
                    "Failed to create shader handle for: %s (id=%u)", pathStr.c_str(), id);
                continue;
            }

            SDL_Log("[Init] Loaded shader id=%u  key=%s", id, entry.key);
            ++loadedCount;
        }
    }

    for (nvrhi::ShaderHandle handle : m_ShaderHandles)
    {
        SDL_assert(handle && "One or more shaders failed to load, see previous error logs");
    }

    SDL_Log("[Init] %zu / %u shader(s) loaded from %zu file(s)",
            loadedCount, ShaderID::COUNT, fileToIDs.size());
}

void NvrhiErrorCallback::message(nvrhi::MessageSeverity severity, const char* messageText)
{
    const char* severityStr = "Unknown";
    switch (severity)
    {
    case nvrhi::MessageSeverity::Info:
        severityStr = "Info";
        break;
    case nvrhi::MessageSeverity::Warning:
        severityStr = "Warning";
        break;
    case nvrhi::MessageSeverity::Error:
        severityStr = "Error";
        break;
    case nvrhi::MessageSeverity::Fatal:
        severityStr = "Fatal";
        break;
    }
    SDL_Log("[NVRHI %s] %s", severityStr, messageText);

    // Assert on warning and above
    if (severity >= nvrhi::MessageSeverity::Warning)
    {
        SDL_assert(false && messageText);
    }
}

void Renderer::UnloadShaders()
{
    SDL_Log("[Shutdown] Unloading shaders");
    std::fill(std::begin(m_ShaderHandles), std::end(m_ShaderHandles), nvrhi::ShaderHandle{});
    SDL_Log("[Shutdown] Shaders unloaded");
}

void Renderer::ReloadShaders()
{
    SDL_Log("[HotReload] Reloading shaders requested...");

    // Wait for device to be idle before destroying resources that might be in use
    m_RHI->m_NvrhiDevice->waitForIdle();

    // Clear all caches
    m_GraphicsPipelineCache.clear();
    m_MeshletPipelineCache.clear();
    m_ComputePipelineCache.clear();
    m_BindingLayoutCache.clear();
    UnloadShaders();

    SDL_Log("[HotReload] Caches cleared. Re-loading shaders from disk...");

    LoadShaders();

    SDL_Log("[HotReload] Shader reload complete.");
    m_RequestedShaderReload = false;
}

nvrhi::ShaderHandle Renderer::GetShaderHandle(uint32_t shaderID) const
{
    SDL_assert(shaderID < ShaderID::COUNT && "Invalid shader ID");
    return m_ShaderHandles[shaderID];
}

nvrhi::TextureHandle Renderer::GetCurrentBackBufferTexture() const
{
    return m_RHI->m_NvrhiSwapchainTextures[m_SwapChainImageIdx];
}

void Renderer::SaveBackBufferScreenshot()
{
    PROFILE_FUNCTION();
    
    // Get the backbuffer texture
    nvrhi::TextureHandle backbuffer = GetCurrentBackBufferTexture();

    // Get backbuffer dimensions
    const nvrhi::TextureDesc& bbDesc = backbuffer->getDesc();
    uint32_t width = bbDesc.width;
    uint32_t height = bbDesc.height;
    nvrhi::Format format = bbDesc.format;

    SDL_assert(width > 0 && height > 0 && "Backbuffer has invalid dimensions");
    SDL_assert(format != nvrhi::Format::UNKNOWN && "Backbuffer has unknown format");

    // Create a staging texture for readback  
    nvrhi::TextureDesc stagingDesc;
    stagingDesc.width = width;
    stagingDesc.height = height;
    stagingDesc.format = format;
    stagingDesc.debugName = "Screenshot Staging Texture";

    nvrhi::StagingTextureHandle stagingTexture = m_RHI->m_NvrhiDevice->createStagingTexture(stagingDesc, nvrhi::CpuAccessMode::Read);

    // Acquire a command list for the copy operation
    nvrhi::CommandListHandle cmdList = AcquireCommandList();

    {
        // Copy from backbuffer to staging texture
        ScopedCommandList scoped(cmdList, "Screenshot Copy");
        cmdList->copyTexture(stagingTexture, nvrhi::TextureSlice{}, backbuffer, nvrhi::TextureSlice{});
    }

    // Execute the copy now; the explicit wait below is what synchronizes the readback.
    ExecutePendingCommandLists();

    // With frame pipelining the submission above does not wait for the GPU, and the staging texture must not be
    // mapped before the copy has executed.
    m_RHI->m_NvrhiDevice->waitForIdle();

    // Map the staging texture and read the data
    size_t rowPitch = 0;
    void* mappedData = m_RHI->m_NvrhiDevice->mapStagingTexture(stagingTexture, nvrhi::TextureSlice{}, nvrhi::CpuAccessMode::Read, &rowPitch);
    SDL_assert(mappedData && "Failed to map staging texture for screenshot");

    // Get the base path where to save the screenshot
    const char* basePath = SDL_GetBasePath();
    std::string screenshotPath{ basePath };
    screenshotPath += "screenshot.png";

    // PNG rather than JPEG: a comparison screenshot is measured pixel by pixel against another renderer's
    // output, and JPEG's ringing would be the same size as the differences being looked for.
    const size_t tightPitch = static_cast<size_t>(width) * 4;
    if (rowPitch == tightPitch)
    {
        const int writeResult = stbi_write_png(screenshotPath.c_str(), (int)width, (int)height, 4, mappedData, (int)tightPitch);
        SDL_assert(writeResult && "Failed to write screenshot using stb_image_write");
    }
    else
    {
        // The staging copy is aligned per row, so the rows have to be repacked before encoding.
        std::vector<uint8_t> pixels(tightPitch * height);
        for (uint32_t y = 0; y < height; ++y)
        {
            std::memcpy(pixels.data() + y * tightPitch, static_cast<const uint8_t*>(mappedData) + y * rowPitch, tightPitch);
        }
        const int writeResult = stbi_write_png(screenshotPath.c_str(), (int)width, (int)height, 4, pixels.data(), (int)tightPitch);
        SDL_assert(writeResult && "Failed to write screenshot using stb_image_write");
    }

    // Unmap the staging texture
    m_RHI->m_NvrhiDevice->unmapStagingTexture(stagingTexture);
}

// ----------------------------------------------------------------------------
// InitializeGPUStack � shared helper called by Initialize().
// Assumes m_Window is already set.
//
// Responsibilities:
//   � Create + init the D3D12 RHI device
//   � Create the swapchain against the given window
//   � Initialise static bindless texture + sampler heaps
//   � Load compiled shader blobs
//   � Bring up CommonResources (samplers, states, default textures)
//   � Allocate per-renderer GPU timer queries
//   � Flush any pending upload command lists
//
// Returns true on success, false on any fatal failure.
// ----------------------------------------------------------------------------
bool Renderer::InitializeGPUStack(SDL_Window* window)
{
    m_RHI = CreateGraphicRHI();
    m_RHI->Initialize(window);

    if (!m_RHI->m_NvrhiDevice)
    {
        SDL_LOG_ASSERT_FAIL("NVRHI device is null after RHI initialization",
                            "[Init] RHI device creation failed");
        return false;
    }

    SDL_assert(m_RHI->m_NvrhiDevice->queryFeatureSupport(nvrhi::Feature::HeapDirectlyIndexed));
    SDL_assert(m_RHI->m_NvrhiDevice->queryFeatureSupport(nvrhi::Feature::Meshlets));
    SDL_assert(m_RHI->m_NvrhiDevice->queryFeatureSupport(nvrhi::Feature::RayQuery));
    SDL_assert(m_RHI->m_NvrhiDevice->queryFeatureSupport(nvrhi::Feature::RayTracingAccelStruct));

    // Both streaming systems spend this number, so it starts at what the OS says this application may use rather
    // than at an arbitrary constant; --stream-budget overrides it, and the panel's slider drives it at runtime.
    m_StreamingBudgetMB = m_RHI->GetVRAMBudgetBytes() / (1024ull * 1024ull);
    if (m_StreamingBudgetMB == 0)
        m_StreamingBudgetMB = m_RHI->GetVRAMTotalBytes() / (1024ull * 1024ull);
    if (Config::Get().m_StreamingBudgetMiB != 0)
        m_StreamingBudgetMB = Config::Get().m_StreamingBudgetMiB;
    SDL_Log("[Streaming] VRAM budget: %llu MB (card has %llu MB)", static_cast<unsigned long long>(m_StreamingBudgetMB),
            static_cast<unsigned long long>(m_RHI->GetVRAMTotalBytes() / (1024ull * 1024ull)));

    if (Config::Get().m_bEnableDirectStorage)
    {
        if (!m_DirectStorage.Initialize(*m_RHI, Config::Get().m_DirectStorageStagingMiB,
                                        Config::Get().m_DirectStorageQueueCapacity))
            SDL_Log("[Init] DirectStorage unavailable, continuing without it");
    }
    else
    {
        SDL_Log("[Init] DirectStorage disabled via command line");
    }

    // Opacity micromaps need DXR 1.2; optional, so a device without it simply renders as before.
    m_bOmmSupported = m_RHI->m_NvrhiDevice->queryFeatureSupport(nvrhi::Feature::RayTracingOpacityMicromap);
    m_bEnableOmm = m_bOmmSupported && Config::Get().m_EnableOmm;
    m_bComputeRaster = Config::Get().m_bComputeRaster;
    SDL_Log("[Init] Compute software raster: %s (half-extent <= %.1f px)", m_bComputeRaster ? "on" : "off",
            static_cast<double>(Config::Get().m_ComputeRasterPixels));
    SDL_Log("[Init] Transparent technique: list OIT (layers %d, pool %d MB)", Config::Get().m_OitLayers,
            Config::Get().m_OitPoolMiB);
    if (Config::Get().m_bNoTAA)
        m_bTAAEnabled = false;
    if (Config::Get().m_OmmDebugPrimitive >= 0 || Config::Get().m_OmmDumpMipsPrimitive >= 0)
    {
        m_OmmDebugMode = 1;
    }
    SDL_Log("[Init] Opacity micromaps: %s", m_bOmmSupported ? (m_bEnableOmm ? "supported" : "supported, disabled")
                                                            : "unsupported");
    // Sampler feedback drives tiled-texture streaming, but it is optional: capture
    // tools such as RenderDoc do not implement it, so fall back to synthesising the
    // feedback map instead of asserting. See IsSamplerFeedbackEnabled().
    {
        const bool bSupported = m_RHI->m_NvrhiDevice->queryFeatureSupport(nvrhi::Feature::SamplerFeedback);
        if (!bSupported)
            SDL_Log("[Init] Device does not support sampler feedback — streaming will request the finest mip of every texture");
        if (Config::Get().m_DisableSamplerFeedback)
            SDL_Log("[Init] Sampler feedback disabled via command line");
        m_bSamplerFeedbackEnabled = bSupported && !Config::Get().m_DisableSamplerFeedback;
    }

    int windowWidth  = 0;
    int windowHeight = 0;
    SDL_GetWindowSize(window, &windowWidth, &windowHeight);

    if (!m_RHI->CreateSwapchain(static_cast<uint32_t>(windowWidth),
                                static_cast<uint32_t>(windowHeight)))
    {
        SDL_LOG_ASSERT_FAIL("Swapchain creation failed", "[Init] CreateSwapchain failed");
        return false;
    }

    // Bindless heaps must exist before CommonResources::Initialize() runs.
    InitializeStaticBindlessTextures();
    InitializeStaticBindlessSamplers();

    // Shaders must be loaded before CommonResources uploads textures via
    // command lists (the upload path calls AcquireCommandList internally).
    LoadShaders();

    // CommonResources: samplers, raster/blend/depth states, default textures.
    CommonResources::GetInstance().Initialize();
    CommonResources::GetInstance().RegisterDefaultTextures();

    // Both bindless tables reserve far more slots than a scene needs, and only the registered ones are
    // written. Left alone, the rest of the shader-visible heap holds descriptors no copy ever produced: the
    // PIX capturer reports those as "Invalid/Uninitialized descriptor used in command list event" on every
    // event that binds the heap, and a stray index would read them. Fill them once the defaults exist.
    FillUnusedBindlessSlots();

    // GPU timer queries for the Renderer itself.
    m_GPUQueries[0] = m_RHI->m_NvrhiDevice->createTimerQuery();
    m_GPUQueries[1] = m_RHI->m_NvrhiDevice->createTimerQuery();

    // Per-scope timings for the Profiler panel. Created before any pass records, since the queries have to
    // exist before a scope can start one.
    m_GpuPassTimers.Initialize(m_RHI->m_NvrhiDevice);

    m_ImGuiLayer.Initialize();

    // Initialize renderers now that shaders and device are ready
    for (const auto& [name, creator] : RendererRegistry::GetCreators())
    {
        std::shared_ptr<IRenderer> renderer = creator();
        renderer->Initialize();
        
        m_Renderers.push_back(renderer);
    }

    // A stats frame is a scripted comparison run, where nothing can open the panel. Arm the pipeline-statistics
    // query on the opaque renderer so the same log line can say how much geometry each draw path pushed, which
    // is the whole question when one path is slower than the other.
    if (Config::Get().m_ClusterStatsFrame >= 0)
    {
        for (size_t i = 0; i < m_Renderers.size(); ++i)
        {
            if (std::string_view(m_Renderers[i]->GetName()) == "Opaque Renderer")
            {
                m_SelectedRendererIndexForPipelineStatistics = int(i);
                break;
            }
        }
    }

    // Flush any pending uploads from CommonResources::Initialize().
    ExecutePendingCommandLists();

    return true;
}

void Renderer::Initialize()
{
    ScopedTimerLog initScope{"[Timing] Init phase:"};

    MicroProfileOnThreadCreate("Main");
    MicroProfileSetEnableAllGroups(true);
    MicroProfileSetForceMetaCounters(true);

    PROFILE_FUNCTION();

    // One pool for the whole run, with a worker per logical core: loading is one CPU-bound burst (mesh cook,
    // acceleration structures, OMM bakes) that wants the whole machine, and the frame loop then records its passes
    // on those same threads. Shrinking it once the load is done would retire the load's microprofile rows and
    // register a second set of threads, leaving a capture with a block of empty rows.
    SDL_Log("[Tasks] %u worker threads", GetTaskWorkerCount());

    InitSDL();

    m_Window = CreateWindowScaled();
    if (!m_Window)
    {
        SDL_Quit();
        return;
    }

    // PIX captures a swapchain through a window handle; without it a windowed app can capture a frame PIX
    // does not treat as the target.
    if (g_Pix.IsAvailable())
    {
        g_Pix.SetTargetWindow(SDL_GetPointerProperty(SDL_GetWindowProperties(m_Window),
                                                     SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    }

    if (!InitializeGPUStack(m_Window))
    {
        Shutdown();
        return;
    }

    m_CameraStateManager.Initialize();

    ApplyRenderingModeDefaults(m_Mode);

    // Ablations for comparison runs: switch one pass off and see which way the image moves. They have to be
    // applied after the mode defaults, which otherwise put the switches back.
    if (Config::Get().m_bNoRTShadows)
    {
        m_EnableRTShadows = false;
    }
    if (Config::Get().m_bNoReSTIRDI)
    {
        m_EnableReSTIRDI = false;
    }
    if (Config::Get().m_bNoAutoExposure)
    {
        m_EnableAutoExposure = false;
    }
    if (Config::Get().m_bNoIndirect)
    {
        m_IndirectLightingTechnique = srrhi::IndirectLightingMode::INDIRECT_LIGHTING_MODE_NONE;
    }
    if (Config::Get().m_bNoDenoise)
    {
        m_EnableReSTIRDenoising = false;
    }
    if (Config::Get().m_bNoSky)
    {
        m_EnableSky = false;
    }
    if (const float taaSharpness = Config::Get().m_TaaSharpness; taaSharpness >= 0.0f)
    {
        m_TAASharpness = taaSharpness;
    }

    InitStreaming();

    // The scene load records its uploads and acceleration structure builds and submits them at the end of this
    // function, so a capture of frame 0 has to be opened before the load: inside the frame loop the bracket would
    // start after those command lists are already executed. The loop's own request for frame 0 is then refused
    // ("a capture is already running") and its EndFrameCapture closes this one.
    if (g_RenderDoc.IsAvailable() && Config::Get().m_RenderDocCaptureFrame == 0)
    {
        SDL_Log("[RenderDoc] Opening the frame 0 capture before scene load, so the load's command lists are in it");
        g_RenderDoc.BeginFrameCapture();
    }

    // Load scene (if configured) after all renderer resources are ready
    m_Scene.LoadScene();

    if (Config::Get().m_bClusterStats)
    {
        LogSceneClusterStats(m_Scene);
    }

    // Restore saved camera state (overrides GLTF camera if present)
    {
        const std::string& scenePath = Config::Get().m_ScenePath;
        if (!scenePath.empty())
        {
            m_CameraStateManager.SetScenePath(scenePath);
            CameraSavedState saved;
            if (m_CameraStateManager.LoadCamera(scenePath, saved))
            {
                m_Scene.m_Camera.SetPosition(saved.position);
                m_Scene.m_Camera.SetYaw(saved.yaw);
                m_Scene.m_Camera.SetPitch(saved.pitch);
                SDL_Log("[CameraState] Restored camera for scene: %s", scenePath.c_str());
            }
        }
    }

    // A scene's own cameras are otherwise only reachable from the panel, so a scripted run has to name the one it
    // wants. Applied after the saved camera state, which is the pose a previous run left behind.
    if (const int cameraIndex = Config::Get().m_CameraIndex; cameraIndex >= 0)
    {
        if (cameraIndex < static_cast<int>(m_Scene.m_Cameras.size()))
        {
            m_Scene.m_SelectedCameraIndex = cameraIndex;
            SetCameraFromSceneCamera(m_Scene.m_Cameras[cameraIndex]);
            SDL_Log("[Camera] glTF camera %d applied (%s)", cameraIndex,
                m_Scene.m_Cameras[cameraIndex].m_Name.c_str());
        }
        else
        {
            SDL_Log("[Camera] glTF camera %d does not exist: the scene has %zu", cameraIndex, m_Scene.m_Cameras.size());
            SDL_assert(false && "--camera index out of range for this scene");
        }
    }

    // A comparison against another renderer needs the same projection on both sides. The FOV otherwise stays at
    // ProjectionParams' default until a camera is picked in the panel, so the state restore above does not set it.
    if (const float fovDegrees = Config::Get().m_FovDegrees; fovDegrees > 0.0f)

    if (const float exposureStops = Config::Get().m_ExposureCompensationStops; exposureStops != 0.0f)
    {
        m_Scene.m_Camera.m_ExposureCompensation = exposureStops;
        SDL_Log("[Camera] Exposure compensation set to %.2f stops", exposureStops);
    }

    // Initialize renderers with scene-dependent resources
    for (const std::shared_ptr<IRenderer>& renderer : m_Renderers)
    {
        renderer->PostSceneLoad();
    }

    ExecutePendingCommandLists();
}

void Renderer::Run()
{
    ScopedTimerLog runScope{"[Timing] Run phase:"};

    SDL_Log("[Run ] Entering main loop");
    SDL_Log("[FramePipeline] %s: %u frame(s) in flight, %u render-graph heap set(s), %u swapchain buffer(s)",
            Config::Get().m_EnableFramePipelining ? "enabled" : "disabled",
            Config::Get().m_EnableFramePipelining ? kFramesInFlight : 1u,
            Config::Get().m_EnableFramePipelining ? RenderGraph::kFrameSetCount : 1u,
            GraphicRHI::SwapchainImageCount);
    SDL_assert(GraphicRHI::SwapchainImageCount >= kFramesInFlight);

    // The pacer, not the GPU, is what ends most debug-view frames: the loop sleeps to hit this and the GPU then idles
    // for the rest of the frame. 0 leaves it unpaced, which is how the CPU's real submission rate is measured.
    m_TargetFPS = Config::Get().m_TargetFPS;

    while (m_Running)
    {
        PROFILE_SCOPED("Frame");
        const uint64_t frameStart = SDL_GetTicksNS();
        const uint32_t kFrameDurationNs = m_TargetFPS > 0 ? SDL_NS_PER_SECOND / m_TargetFPS : 0;

        // Starts this frame's GPU timing. The values themselves are read back in ExecutePendingCommandLists,
        // which is where the previously submitted work is known to have finished.
        m_GpuPassTimers.BeginFrame();

        {
            PROFILE_SCOPED("Event Polling");

            SDL_Event event;
            while (SDL_PollEvent(&event))
            {
                m_ImGuiLayer.ProcessEvent(event);
                m_Scene.m_Camera.ProcessEvent(event);

                if (event.type == SDL_EVENT_QUIT)
                {
                    SDL_Log("[Run ] Received quit event");
                    m_Running = false;
                    break;
                }

                if (event.type == SDL_EVENT_KEY_DOWN)
                {
                    if (event.key.scancode == SDL_SCANCODE_F5)
                    {
                        m_RequestedShaderReload = true;
                    }

                    if ((event.key.mod & SDL_KMOD_CTRL) != 0 && event.key.scancode == SDL_SCANCODE_P)
                    {
                        SaveBackBufferScreenshot();
                    }
                }
            }
        };

        if (m_RequestedShaderReload)
        {
            ReloadShaders();
        }

        // Scripted camera motion: the streaming and masked-shadow problems only show up while the camera moves,
        // and a scripted run has no way to drive the mouse. The step is a fixed 1/60 s rather than the measured
        // frame time: a comparison run has to reach the same pose on the same frame whatever the frame rate was,
        // which is the whole point of the switch.
        if (const float spinDegreesPerSecond = Config::Get().m_CameraSpinDegreesPerSecond; spinDegreesPerSecond != 0.0f)
        {
            constexpr float kSpinStepSeconds = 1.0f / 60.0f;
            m_Scene.m_Camera.SetYaw(m_Scene.m_Camera.GetYaw() + DirectX::XMConvertToRadians(spinDegreesPerSecond) * kSpinStepSeconds);
        }

        // A comparison run stops as soon as its frame is on disk. This sits before the swapchain acquire, so
        // the backbuffer still holds the frame that was just presented.
        if (Config::Get().m_ScreenshotFrame == static_cast<int>(m_FrameNumber))
        {
            SaveBackBufferScreenshot();
            m_Running = false;
        }

        // A capture spans one whole frame, swapchain acquire to present. Requested either from the ImGui
        // panel (the next frame brackets it) or from --renderdoc-capture-frame.
        const bool bRenderDocCapture = g_RenderDoc.IsAvailable() &&
            (m_bRenderDocCaptureRequested ||
             Config::Get().m_RenderDocCaptureFrame == static_cast<int>(m_FrameNumber));
        if (bRenderDocCapture)
        {
            g_RenderDoc.BeginFrameCapture();
        }

        // PIX brackets the same span. The two are mutually exclusive: both tools hook the same command queue,
        // and a capture inside a capture is not something either of them supports.
        const bool bPixCapture = g_Pix.IsAvailable() &&
            (m_bPixCaptureRequested ||
             Config::Get().m_PixCaptureFrame == static_cast<int>(m_FrameNumber));
        SDL_assert(!(bRenderDocCapture && bPixCapture) && "RenderDoc and PIX captures cannot overlap");
        const bool bPixCaptureActive = bPixCapture && !bRenderDocCapture && g_Pix.BeginCapture(m_FrameNumber);

        const bool bSwapChainImageAcquireSuccess = m_RHI->AcquireNextSwapchainImage(&m_AcquiredSwapchainImageIdx);
        const uint64_t markAcquireNs = SDL_GetTicksNS();
        
        ScheduleTask([this]() {
            PROFILE_SCOPED("Garbage Collection");
            m_RHI->m_NvrhiDevice->runGarbageCollection();
        }, /*bImmediateExecute=*/true);

        // Prepare ImGui UI (NewFrame + UI creation + ImGui::Render)
        m_ImGuiLayer.UpdateFrame();
        const uint64_t markImGuiNs = SDL_GetTicksNS();

        // The panel runs before the passes are recorded and the swapchain image is only acquired, so a rebuild
        // it asked for lands in this frame's command lists.
        if (m_bOmmRebuildRequested)
        {
            m_bOmmRebuildRequested = false;
            m_RHI->m_NvrhiDevice->waitForIdle();
            m_Scene.BuildAccelerationStructures();
        }

        // The debug view's classification texture is rebuilt from the CPU bake data when the selection changes.
        UpdateOmmDebugTexture();

        // Update animations
        if (m_EnableAnimations)
        {
            m_Scene.Update(static_cast<float>(m_FrameTime / 1000.0));
        }

        // Upload any dirty instance transforms before the renderers run.
        UploadDirtyInstanceTransforms();

        if (m_Scene.m_LightsDirty)
        {
            SceneLoader::CreateAndUploadLightBuffer(m_Scene);
            m_Scene.m_LightsDirty = false;
        }

        // Upload material constants for materials changed by emissive intensity animations.
        UploadDirtyMaterialConstants();

        // Update camera (camera retrieves frame time internally)
        m_Scene.m_ViewPrev = m_Scene.m_View;
        m_Scene.m_Camera.Update();

        int windowW, windowH;
        SDL_GetWindowSize(m_Window, &windowW, &windowH);
        m_Scene.m_ViewPrev = m_Scene.m_View;
        m_Scene.m_Camera.FillPlanarViewConstants(m_Scene.m_View, (float)windowW, (float)windowH);

        const int readIndex = m_FrameNumber % 2;
        const int writeIndex = (m_FrameNumber + 1) % 2;

        // GPU query for frame timer is super expensive on the CPU for some reason. i give up using it
        if constexpr (false)
        {
            PROFILE_SCOPED("GPU Frame Start");
            nvrhi::CommandListHandle cmd = AcquireCommandList();
            ScopedCommandList scopedCmd{ cmd, "GPU Frame Start" };
            m_RHI->m_NvrhiDevice->resetTimerQuery(m_GPUQueries[readIndex]);
            scopedCmd->beginTimerQuery(m_GPUQueries[writeIndex]);
        }

        // Update texture streaming -> pre-render phase:
        // flush async uploads, BeginFrame, tile submit, UpdateTileMappings.
        //
        // Recorded on the calling thread, before the render passes are scheduled: the tile mappings and
        // MinMip updates it issues have to be in effect for this frame's draws, and D3D12 applies them
        // in queue order. Scheduling it as a task would race the pass tasks for that order, and a pass
        // that ran first would sample a tile map that does not match the residency the shaders read.
        {
            nvrhi::CommandListHandle cmd = AcquireCommandList();
            UpdateStreamingPreRender(cmd);
        }
        const uint64_t markStreamingPreNs = SDL_GetTicksNS();

        ScheduleAndRunAllRenderers();

        // Wait for all render passes to finish recording
        WaitForAllTasks();

        m_RenderGraph.PostRender();
        const uint64_t markRecordNs = SDL_GetTicksNS();

        // The graph's own Markdown export, for a scripted layout comparison: two runs dumped on the same frame
        // must write byte-identical files.
        if (Config::Get().m_RenderGraphDumpFrame == static_cast<int>(m_FrameNumber))
        {
            const std::string dumpPath =
                (std::filesystem::path{ SDL_GetBasePath() } / ("rendergraph_dump_" + std::to_string(m_FrameNumber) + ".md")).string();
            std::ofstream dumpFile(dumpPath, std::ios::binary);
            dumpFile << m_RenderGraph.ExportToString();
            SDL_Log("[RenderGraph] Wrote %s", dumpPath.c_str());
        }

        // Update texture streaming -> post-render phase:
        // ResolveFeedback (reads sampler feedback written by GBuffer pass) + EndFrame.
        UpdateStreamingPostRender();
        const uint64_t markStreamingPostNs = SDL_GetTicksNS();

        // GPU query for frame timer is super expensive on the CPU for some reason. i give up using it
        if constexpr (false)
        {
            PROFILE_SCOPED("GPU Frame End");
            nvrhi::CommandListHandle cmd = AcquireCommandList();
            ScopedCommandList scopedCmd{ cmd, "GPU Frame End" };
            scopedCmd->endTimerQuery(m_GPUQueries[writeIndex]);
        }

        // Execute any queued GPU work in submission order
        ExecutePendingCommandLists();
        const uint64_t markExecuteNs = SDL_GetTicksNS();

        LogClusterCounters();
        PollClusterCounters();

        // Present swapchain
        SDL_assert(bSwapChainImageAcquireSuccess);
        SDL_assert(m_SwapChainImageIdx == m_SwapChainImageIdx);
        if (!m_RHI->PresentSwapchain(m_SwapChainImageIdx))
        {
            SDL_LOG_ASSERT_FAIL("PresentSwapchain failed", "[Run ] PresentSwapchain failed");
            break;
        }
        m_SwapChainImageIdx = 1 - m_SwapChainImageIdx;
        const uint64_t markPresentNs = SDL_GetTicksNS();

        if (bRenderDocCapture)
        {
            const bool bCaptured = g_RenderDoc.EndFrameCapture();
            m_bRenderDocCaptureRequested = false;
            m_RenderDocLastCapturePath = g_RenderDoc.GetNewestCapturePath();

            // A scripted capture is the whole point of the run: stop as soon as it is on disk.
            if (bCaptured && Config::Get().m_RenderDocCaptureFrame >= 0)
            {
                m_Running = false;
            }
        }

        if (bPixCaptureActive)
        {
            const bool bCaptured = g_Pix.EndCapture();
            m_bPixCaptureRequested = false;
            m_PixLastCapturePath = g_Pix.GetNewestCapturePath();

            if (bCaptured && Config::Get().m_PixCaptureFrame >= 0)
            {
                m_Running = false;
            }
        }

        const uint64_t workTimeNs = SDL_GetTicksNS() - frameStart;

        // Sleep to maintain target framerate (if needed)
        if (m_TargetFPS > 0 && workTimeNs < kFrameDurationNs)
        {
            PROFILE_SCOPED("Sleep");
            SDL_DelayPrecise(kFrameDurationNs - workTimeNs);
        }

        // Recompute total frame time (including any sleep) so reported FPS matches ImGui's DeltaTime
        const uint64_t totalFrameTime = SDL_GetTicksNS() - frameStart;

        // Calculate frame time (ms) and FPS
        m_FrameTime = SDL_NS_TO_MS(static_cast<double>(totalFrameTime));
        if (m_FrameTime > 0.0)
            m_FPS = 1000.0 / m_FrameTime;

        // The menu bar reports CPU cost, so the submission stall is taken back out: when the GPU is the
        // bottleneck, ExecutePendingCommandLists blocks on waitForIdle and m_FrameTime follows the GPU.
        m_CpuTime = m_FrameTime - m_ExecuteWaitTime;

        // The first frames carry the scene load's uploads and the first PSO compilations, so they are slow by
        // definition and would drown out a real hitch.
        constexpr uint64_t kHitchWarmupFrames = 60;

        // A frame that overran its budget is logged with the state that sideways movement produced: GPU stalls
        // show up here too, because the CPU blocks in submission or present while the queue drains.
        if (const float hitchThresholdMs = Config::Get().m_HitchLogThresholdMs;
            hitchThresholdMs > 0.0f && m_FrameNumber > kHitchWarmupFrames && m_FrameTime > hitchThresholdMs)
        {
            const nvfeedback::FeedbackManagerStats& stats = m_FeedbackManager->GetStats();
            const double ms = 1.0 / 1000000.0;
            const uint64_t marks[] = { frameStart, markAcquireNs, markImGuiNs, markStreamingPreNs, markRecordNs,
                                       markStreamingPostNs, markExecuteNs, markPresentNs };
            SDL_Log("[Hitch] frame %llu took %.1f ms | gpu %.1f | cpu: swapchain %.1f, imgui %.1f, streaming-pre %.1f, record %.1f,"
                    " streaming-post %.1f, submit %.1f, present %.1f, tail %.1f | tiles submitted %u | tile memory %.1f MB"
                    " in %u heaps | tiles %u/%u (standby %u) | mappings %.2f ms | VRAM %.1f MB",
                    static_cast<unsigned long long>(m_FrameNumber), m_FrameTime,
                    static_cast<double>(GetTotalGpuTimeMs()),
                    static_cast<double>(marks[1] - marks[0]) * ms, static_cast<double>(marks[2] - marks[1]) * ms,
                    static_cast<double>(marks[3] - marks[2]) * ms, static_cast<double>(marks[4] - marks[3]) * ms,
                    static_cast<double>(marks[5] - marks[4]) * ms, static_cast<double>(marks[6] - marks[5]) * ms,
                    static_cast<double>(marks[7] - marks[6]) * ms,
                    static_cast<double>(SDL_GetTicksNS() - marks[7]) * ms,
                    m_TilesSubmittedThisFrame,
                    static_cast<double>(stats.m_HeapAllocationInBytes) / (1024.0 * 1024.0), stats.m_NumHeaps,
                    stats.m_TilesAllocated, stats.m_TilesTotal, stats.m_TilesStandby,
                    stats.m_CpuTimeUpdateTileMappings * 1000.0,
                    static_cast<double>(m_RHI->GetVRAMUsageMB()));
        }

        // Which pass absorbs the spike is the whole question, and a hitch this rare cannot be caught by hand.
        if (const float hitchDumpThresholdMs = Config::Get().m_HitchDumpThresholdMs;
            hitchDumpThresholdMs > 0.0f && m_FrameNumber > kHitchWarmupFrames && m_FrameTime > hitchDumpThresholdMs)
        {
            const std::string dumpPath = (std::filesystem::path{ SDL_GetBasePath() } / "profiler_dump.html").string();
            SDL_Log("[Hitch] frame %llu took %.1f ms; writing %s and stopping",
                    static_cast<unsigned long long>(m_FrameNumber), m_FrameTime, dumpPath.c_str());
            MicroProfileDumpFileImmediately(dumpPath.c_str(), nullptr, nullptr);
            m_Running = false;
        }

        // Increment frame number for double buffering
        m_FrameNumber++;

        // Periodic camera-state save (every 1 s, only if camera moved). A scripted spin is a test pose, not the
        // user's viewpoint, so it must not overwrite the saved state.
        if (!Config::Get().m_ScenePath.empty() && Config::Get().m_CameraSpinDegreesPerSecond == 0.0f)
        {
            CameraSavedState state;
            state.position = m_Scene.m_Camera.GetPosition();
            state.yaw     = m_Scene.m_Camera.GetYaw();
            state.pitch   = m_Scene.m_Camera.GetPitch();
            m_CameraStateManager.Update(state);
        }

        MicroProfileFlip(nullptr);
    }
}

void Renderer::Shutdown()
{
    ScopedTimerLog shutdownScope{"[Timing] Shutdown phase:"};

    // The pool goes first: a worker reports its exit to microprofile as it leaves, and MicroProfileShutdown below
    // frees the per-thread logs that report writes to. A pool whose threads outlive that call faults on the way out.
    ShutdownTaskExecutor();

    // Every phase is logged, and the log ends with the device release (see ~D3D12GraphicRHI): a line
    // printed after that one means something still held a GPU handle past the device's lifetime.
    SDL_Log("[Shutdown] Waiting for idle");
    MicroProfileShutdown();

    m_RHI->m_NvrhiDevice->waitForIdle();
    m_RHI->m_NvrhiDevice->runGarbageCollection();

    SDL_Log("[Shutdown] Render graph");
    m_RenderGraph.Shutdown();

    SDL_Log("[Shutdown] Command lists");
    m_InFlightCommandLists.clear();
    m_PendingCommandLists.clear();
    m_CommandListFreeList.clear();
    for (FrameSubmission& submission : m_FrameSubmissions)
    {
        submission.m_Event = nullptr;
        submission.m_bPending = false;
    }

    SDL_Log("[Shutdown] ImGui layer");
    m_ImGuiLayer.Shutdown();

    SDL_Log("[Shutdown] Bindless heaps");
    m_StaticTextureDescriptorTable = nullptr;
    m_StaticTextureBindingLayout = nullptr;
    m_NextTextureIndex = 0;

    m_StaticSamplerDescriptorTable = nullptr;
    m_StaticSamplerBindingLayout = nullptr;

    // Stop the camera-state async worker before tearing down the scene
    // (Scene::Shutdown calls SaveCamera synchronously).
    SDL_Log("[Shutdown] Camera-state worker");
    m_CameraStateManager.StopAsyncWorker();

    // Shutdown texture streaming before scene resources are released
    SDL_Log("[Shutdown] Texture streaming");
    ShutdownStreaming();

    SDL_Log("[Shutdown] DirectStorage");
    m_DirectStorage.Shutdown();

    // Shutdown scene and free its GPU resources
    SDL_Log("[Shutdown] Scene");
    m_Scene.Shutdown();

    // Free renderer instances
    SDL_Log("[Shutdown] %zu renderer instance(s)", m_Renderers.size());
    m_Renderers.clear();

    SDL_Log("[Shutdown] GPU timers and pipeline caches");
    m_GpuPassTimers.Shutdown();
    m_GPUQueries[0] = nullptr;
    m_GPUQueries[1] = nullptr;

    m_BindingLayoutCache.clear();
    m_GraphicsPipelineCache.clear();
    m_ComputePipelineCache.clear();
    m_MeshletPipelineCache.clear();

    SDL_Log("[Shutdown] Shaders");
    UnloadShaders();

    m_RHI->m_NvrhiDevice->waitForIdle();
    m_RHI->m_NvrhiDevice->runGarbageCollection();

    // Only the presentation resources go here: the window cannot outlive the swapchain. The device
    // itself is released by ~Renderer together with m_RHI, i.e. after every member above that still
    // holds nvrhi handles has been destroyed.
    SDL_Log("[Shutdown] Swapchain");
    m_RHI->ReleaseSwapchain();

    if (m_Window)
    {
        SDL_Log("[Shutdown] Window");
        SDL_DestroyWindow(m_Window);
        m_Window = nullptr;
    }

    SDL_Log("[Shutdown] SDL");
    SDL_Quit();
    SDL_Log("[Shutdown] Clean exit");
}

// --- Texture Streaming -------------------------------------------------------

void Renderer::InitStreaming()
{
    m_FeedbackManager = std::make_unique<nvfeedback::FeedbackManager>();
    SDL_assert(m_FeedbackManager && "CreateFeedbackManager failed");

    // Create async tile I/O thread pool
    m_AsyncTileIO = std::make_unique<nvfeedback::AsyncTileIO>();
    SDL_assert(m_AsyncTileIO && "Failed to create AsyncTileIO");

    SDL_Log("[Streaming] Initialized: asyncWorkers=%u",
            m_AsyncTileIO->WorkerCount());
}

void Renderer::ShutdownStreaming()
{
    // Wait for in-flight DirectStorage tile batches before releasing the tile heaps and sidecar files.
    while (!m_PendingDirectStorageTileBatches.empty())
    {
        for (size_t i = 0; i < m_PendingDirectStorageTileBatches.size(); )
        {
            const DirectStorage::BatchState state =
                m_DirectStorage.PollBatch(m_PendingDirectStorageTileBatches[i].m_BatchId);
            if (state == DirectStorage::BatchState::Pending)
            {
                ++i;
                continue;
            }
            m_PendingDirectStorageTileBatches.erase(m_PendingDirectStorageTileBatches.begin() + i);
        }
        if (!m_PendingDirectStorageTileBatches.empty())
            SDL_Delay(0);
    }

    // Drain any in-flight async requests before destroying resources
    m_AsyncTileIO->WaitIdle();
    m_AsyncTileIO->Flush(nullptr); // discard completed callbacks (resources about to be freed)
    m_AsyncTileIO.reset();

    for (Scene::StreamingTexture& streamingTexture : m_Scene.m_StreamingTextures)
    {
        if (streamingTexture.m_TileCache)
            streamingTexture.m_TileCache->CloseFile(m_DirectStorage);
    }

    if (m_GeometryStreaming)
    {
        m_GeometryStreaming->Shutdown();
        m_GeometryStreaming.reset();
    }

    m_FeedbackManager.reset();
    if (m_DirectStorageTileRequestsSubmitted > 0 || m_DirectStorageTileFallbackCount > 0)
    {
        SDL_Log("[Streaming] DirectStorage tiles: %llu requests in %u batches, %llu fallback tiles",
            static_cast<unsigned long long>(m_DirectStorageTileRequestsSubmitted),
            m_DirectStorageTileBatchesSubmitted,
            static_cast<unsigned long long>(m_DirectStorageTileFallbackCount));
    }
    SDL_Log("[Streaming] Shutdown complete.");
}

void Renderer::SubmitAsyncTileRequest(uint32_t textureIdx, uint32_t tileIndex, bool bRegisterWrites)
{
    nvfeedback::FeedbackTexture* feedbackTex = m_FeedbackManager->GetTextureByIndex(textureIdx);
    SDL_assert(feedbackTex != nullptr);
    if (!feedbackTex)
        return;

    const int userIndex = feedbackTex->GetUserIndex();
    SDL_assert(userIndex >= 0 && userIndex < (int)m_Scene.m_StreamingTextures.size());
    if (userIndex < 0 || userIndex >= (int)m_Scene.m_StreamingTextures.size())
        return;

    Scene::StreamingTexture& st = m_Scene.m_StreamingTextures[userIndex];
    SDL_assert(st.m_ReservedTexture && st.m_SourceData);
    nvrhi::TextureHandle reservedTex = feedbackTex->GetReservedTexture();
    const nvrhi::TextureDesc& texDesc = reservedTex->getDesc();
    const nvrhi::FormatInfo& fmtInfo = nvrhi::getFormatInfo(texDesc.format);

    std::vector<nvfeedback::FeedbackTextureTileInfo> tileInfos;
    feedbackTex->GetTileInfo(tileIndex, tileInfos);
    SDL_assert(!tileInfos.empty());
    if (bRegisterWrites)
        m_FeedbackManager->RegisterTileWrites(textureIdx, tileIndex, (uint32_t)tileInfos.size());

    for (const nvfeedback::FeedbackTextureTileInfo& tileInfo : tileInfos)
    {
        nvfeedback::TileRequest req;
        req.m_SourceData         = st.m_SourceData;
        req.m_ReservedTexture    = st.m_ReservedTexture;
        req.m_MipLevel           = tileInfo.m_Mip;
        req.m_TileXInTexels      = tileInfo.m_XInTexels;
        req.m_TileYInTexels      = tileInfo.m_YInTexels;
        req.m_TileWidthInTexels  = tileInfo.m_WidthInTexels;
        req.m_TileHeightInTexels = tileInfo.m_HeightInTexels;
        req.m_TextureWidth       = texDesc.width;
        req.m_TextureHeight      = texDesc.height;
        std::memcpy(req.m_MipOffsets, st.m_MipDataOffsets, sizeof(st.m_MipDataOffsets));
        req.m_Format             = texDesc.format;
        req.m_BytesPerBlock      = fmtInfo.bytesPerBlock;
        req.m_BlockSize          = fmtInfo.blockSize;

        req.m_OnComplete = [textureIdx, tileIndex](
                                const nvfeedback::TileRequest& r,
                                const void* tileData, size_t /*tileDataSize*/,
                                nvrhi::ICommandList* cmd)
        {
            SDL_assert(cmd);
            SDL_assert(r.m_ReservedTexture);

            const nvrhi::FormatInfo& fi = nvrhi::getFormatInfo(r.m_Format);
            uint32_t tileBlocksW = (r.m_TileWidthInTexels + fi.blockSize - 1) / fi.blockSize;
            uint32_t rowPitch    = tileBlocksW * fi.bytesPerBlock;

            nvrhi::TextureSlice destSlice{};
            destSlice.x          = r.m_TileXInTexels;
            destSlice.y          = r.m_TileYInTexels;
            destSlice.width      = r.m_TileWidthInTexels;
            destSlice.height     = r.m_TileHeightInTexels;
            destSlice.mipLevel   = r.m_MipLevel;
            destSlice.arraySlice = 0;

            cmd->writeTexture(r.m_ReservedTexture, destSlice, tileData, rowPitch, 0);
            g_Renderer.m_FeedbackManager->OnTileWriteQueued(textureIdx, tileIndex);
        };

        m_AsyncTileIO->Submit(std::move(req));
    }
}

void Renderer::PollDirectStorageTileBatches()
{
    for (size_t i = 0; i < m_PendingDirectStorageTileBatches.size(); )
    {
        PendingDirectStorageTileBatch& batch = m_PendingDirectStorageTileBatches[i];
        const DirectStorage::BatchState state = m_DirectStorage.PollBatch(batch.m_BatchId);
        if (state == DirectStorage::BatchState::Pending)
        {
            ++i;
            continue;
        }

        if (state == DirectStorage::BatchState::Completed)
        {
            for (const PendingDirectStorageTileBatch::TileRef& ref : batch.m_Tiles)
            {
                if (ref.m_TextureIdx < m_FeedbackManager->GetNumTextures())
                    m_FeedbackManager->OnTileWriteQueued(ref.m_TextureIdx, ref.m_TileIndex);
            }
        }
        else
        {
            SDL_Log("[Streaming] DirectStorage tile batch %u failed; falling back to CPU tile I/O", batch.m_BatchId);
            for (const PendingDirectStorageTileBatch::TileRef& ref : batch.m_Tiles)
            {
                if (ref.m_TextureIdx < m_FeedbackManager->GetNumTextures())
                {
                    ++m_DirectStorageTileFallbackCount;
                    SubmitAsyncTileRequest(ref.m_TextureIdx, ref.m_TileIndex, false);
                }
            }
        }

        m_PendingDirectStorageTileBatches.erase(m_PendingDirectStorageTileBatches.begin() + i);
    }
}

void Renderer::UpdateStreamingPreRender(nvrhi::CommandListHandle cmd)
{
    PROFILE_FUNCTION();

    // Completed DirectStorage tile batches become resident before this frame's MinMip rewrite; failed
    // batches fall back to the CPU path through AsyncTileIO.
    PollDirectStorageTileBatches();

    // -- Phase 1+2+3: Flush + tile mapping + UpdateTileMappings + BeginFrame --
    //
    // ORDERING IS CRITICAL for correctness:
    //   Phase 1: Flush() records the copies of the tile data that arrived, and reports each tile write.
    //   Phase 2a: MapPendingTiles() maps those tiles. It must be issued before the copies execute: a
    //            write into an unmapped tile is dropped by the driver, leaving the tile to show
    //            uninitialised memory (black fine-mip regions) once it is mapped.
    //   Phase 2b: UpdateTileMappings() hands the fully written tiles to TTM, making them resident.
    //   Phase 3: BeginFrame() consumes the completed feedback readbacks and queues new tile requests
    //            (limited to kFeedbackTexturesToResolvePerFrame textures per frame); it also evicts tiles.
    //   Phase 3b: UploadMinMipData() writes every texture whose residency changed this frame, so the
    //            shaders never see a MinMip that advertises a mip whose tiles are not mapped with data.
    //
    // Nothing here waits on the GPU: the feedback readback is consumed through event queries, so the
    // only CPU stall left in a frame is the submission itself.

    std::vector<nvfeedback::FeedbackTextureUpdate> newEntries;

    {
        PROFILE_SCOPED("Streaming TileFlush+UpdateMappings+BeginFrame");
        ScopedCommandList scopedCmd{ cmd, "Streaming TileFlush+UpdateMappings+BeginFrame" };

        // Phase 1: Flush completed async tile uploads.
        const uint32_t flushedCount = m_AsyncTileIO->Flush(cmd);

        if constexpr (nvfeedback::kStreamingDebugLog)
        {
            if (flushedCount > 0)
                SDL_Log("[Streaming][PreRender] Phase 1: flushed %u tile write(s) to GPU", flushedCount);
        }

        // Phase 2a: map the tiles that were just written (immediate queue ops, ahead of the copies)
        m_FeedbackManager->MapPendingTiles();

        // Phase 2b: hand the fully written tiles to TTM, so they count as resident
        m_FeedbackManager->UpdateTileMappings();

        // Phase 3: BeginFrame — collect new tile requests.
        // Only release empty heaps when the pending upload queue is empty; releasing
        // heaps while tiles are still pending causes the grow-shrink churn pattern.
        const bool allowHeapRelease = m_PendingTileRequests.empty() &&
            m_PendingDirectStorageTileBatches.empty();
        m_FeedbackManager->BeginFrame(cmd, newEntries, allowHeapRelease);

        // Phase 3b: publish every residency change of this frame (new tiles and evicted ones) into the
        // MinMip textures. Nothing reads them before this frame's draws, which are submitted last.
        m_FeedbackManager->UploadMinMipData(cmd);
    }

    // -- Phase 4: Submit tile requests up to kMaxTilesPerFrame budget --
    // Drain deferred tiles from previous frames first, then new entries.
    // Tiles that exceed the budget are kept in m_PendingTileRequests for next frame.
    // This prevents large single-frame upload batches (e.g. 1623 tiles = 104 MB).
    uint32_t tilesSubmitted = 0;

    // Merge new entries into the pending queue (new entries go to the back)
    for (auto& entry : newEntries)
        m_PendingTileRequests.push_back(std::move(entry));
    newEntries.clear();

    // Hold the whole tile queue while every DirectStorage completion slot is busy, so a disk-latency spike
    // defers tiles to a later frame instead of pushing them onto the CPU fallback path.
    const bool bCanSubmitTiles = !m_DirectStorage.IsAvailable() || m_DirectStorage.HasFreeBatchSlot();
    if (!m_PendingTileRequests.empty() && bCanSubmitTiles)
    {
        PROFILE_SCOPED("Streaming TileSubmit");

        std::vector<nvfeedback::FeedbackTextureUpdate> stillPending;

        struct PendingDirectStorageTile
        {
            DirectStorage::TileRegionRequest m_Request;
            uint32_t m_TextureIdx = UINT32_MAX;
            uint32_t m_TileIndex = 0;
        };
        std::vector<PendingDirectStorageTile> dsSubmissions;

        for (nvfeedback::FeedbackTextureUpdate& texUpdate : m_PendingTileRequests)
        {
            if (tilesSubmitted >= nvfeedback::kMaxTilesPerFrame)
            {
                // Budget exhausted — defer remaining tiles
                stillPending.push_back(std::move(texUpdate));
                continue;
            }

            nvfeedback::FeedbackTexture* feedbackTex = m_FeedbackManager->GetTextureByIndex(texUpdate.m_TextureIdx);
            Scene::StreamingTexture& st = m_Scene.m_StreamingTextures.at(feedbackTex->GetUserIndex());
            SDL_assert(st.m_ReservedTexture && st.m_SourceData);

            nvrhi::TextureHandle reservedTex = feedbackTex->GetReservedTexture();

            std::vector<uint32_t> deferredTilesThisEntry;

            for (uint32_t tileIndex : texUpdate.m_TileIndices)
            {
                if (tilesSubmitted >= nvfeedback::kMaxTilesPerFrame)
                {
                    deferredTilesThisEntry.push_back(tileIndex);
                    continue;
                }

                SDL_assert(!feedbackTex->IsTilePacked(tileIndex));

                std::vector<nvfeedback::FeedbackTextureTileInfo> tileInfos;
                feedbackTex->GetTileInfo(tileIndex, tileInfos);
                SDL_assert(!tileInfos.empty());

                bool bQueuedDirectStorage = false;
                if (m_DirectStorage.IsAvailable() && st.m_TileCache && st.m_TileCache->IsValid() &&
                    tileInfos.size() == 1)
                {
                    const TiledTextureTileRecord* record = st.m_TileCache->GetTileRecord(tileIndex);
                    const nvrhi::TileShape& tileShape = st.m_TileCache->GetTileShape();
                    const nvfeedback::FeedbackTextureTileInfo& tileInfo = tileInfos[0];
                    const uint32_t tileX = tileShape.widthInTexels > 0
                        ? tileInfo.m_XInTexels / tileShape.widthInTexels : UINT32_MAX;
                    const uint32_t tileY = tileShape.heightInTexels > 0
                        ? tileInfo.m_YInTexels / tileShape.heightInTexels : UINT32_MAX;
                    void* nativeResource = m_RHI->GetNativeD3D12TextureResource(reservedTex);
                    if (record && nativeResource && record->m_MipLevel == tileInfo.m_Mip &&
                        record->m_TileX == tileX && record->m_TileY == tileY)
                    {
                        const uint32_t fileHandle = st.m_TileCache->GetOrOpenFile(m_DirectStorage);
                        if (fileHandle != 0)
                        {
                            m_FeedbackManager->RegisterTileWrites(texUpdate.m_TextureIdx, tileIndex, 1);
                            m_FeedbackManager->QueueTileMap(texUpdate.m_TextureIdx, tileIndex);

                            DirectStorage::TileRegionRequest request;
                            request.m_File = fileHandle;
                            request.m_DestinationResource = nativeResource;
                            request.m_FileOffset = record->m_FileOffset;
                            request.m_CompressedSize = record->m_CompressedSize;
                            request.m_UncompressedSize = record->m_UncompressedSize;
                            request.m_Subresource = record->m_MipLevel;
                            request.m_TileX = record->m_TileX;
                            request.m_TileY = record->m_TileY;
                            request.m_TileZ = 0;

                            dsSubmissions.push_back(PendingDirectStorageTile{
                                request, texUpdate.m_TextureIdx, tileIndex });
                            bQueuedDirectStorage = true;
                        }
                    }
                }

                if (!bQueuedDirectStorage)
                {
                    // The tile becomes mappable only once every one of these writes has been recorded.
                    m_FeedbackManager->RegisterTileWrites(texUpdate.m_TextureIdx, tileIndex, (uint32_t)tileInfos.size());
                    SubmitAsyncTileRequest(texUpdate.m_TextureIdx, tileIndex, false);
                }

                tilesSubmitted++;
            }

            if (!deferredTilesThisEntry.empty())
            {
                nvfeedback::FeedbackTextureUpdate deferred;
                deferred.m_TextureIdx = texUpdate.m_TextureIdx;
                deferred.m_TileIndices = std::move(deferredTilesThisEntry);
                stillPending.push_back(std::move(deferred));
            }
        }

        if (!dsSubmissions.empty())
        {
            // Queue the heap mappings before the DirectStorage requests; SubmitTileBatch signals the
            // graphics fence that DirectStorage waits on, so the mappings are visible first.
            m_FeedbackManager->MapPendingTiles();

            std::vector<DirectStorage::TileRegionRequest> requests;
            requests.reserve(dsSubmissions.size());
            for (const PendingDirectStorageTile& submission : dsSubmissions)
                requests.push_back(submission.m_Request);

            const uint32_t batchId = m_DirectStorage.SubmitTileBatch(requests);
            if (batchId != 0)
            {
                PendingDirectStorageTileBatch batch;
                batch.m_BatchId = batchId;
                batch.m_Tiles.reserve(dsSubmissions.size());
                for (const PendingDirectStorageTile& submission : dsSubmissions)
                    batch.m_Tiles.push_back({ submission.m_TextureIdx, submission.m_TileIndex });
                m_PendingDirectStorageTileBatches.push_back(std::move(batch));
                m_DirectStorageTileRequestsSubmitted += dsSubmissions.size();
                ++m_DirectStorageTileBatchesSubmitted;
            }
            else
            {
                SDL_Log("[Streaming] DirectStorage tile batch submit failed; falling back to CPU for %zu tiles",
                    dsSubmissions.size());
                for (const PendingDirectStorageTile& submission : dsSubmissions)
                {
                    ++m_DirectStorageTileFallbackCount;
                    SubmitAsyncTileRequest(submission.m_TextureIdx, submission.m_TileIndex, false);
                }
            }
        }

        m_PendingTileRequests = std::move(stillPending);
    }

    m_TilesSubmittedThisFrame = tilesSubmitted;

    // Geometry streaming runs after the texture exchange: both are "device asks, host serves", and the plan keeps
    // the geometry patches after the texture patches. The group arena this leaves behind is what this frame's
    // traversal and cluster draw read. It takes its own command list - the phases above closed the one they were
    // given, and a list must be executed before it is reopened.
    if (m_GeometryStreaming)
    {
        nvrhi::CommandListHandle streamCmd = AcquireCommandList();
        ScopedCommandList scopedStreamCmd{ streamCmd, "Cluster Streaming" };
        m_GeometryStreaming->PreRender(streamCmd);
    }
}

void Renderer::UpdateStreamingPostRender()
{
    PROFILE_FUNCTION();

    // -- Phase E: ResolveFeedback --
    // Called AFTER ScheduleAndRunAllRenderers() so the GBuffer pass has written
    // sampler feedback into the UAV feedback textures.
    {
        nvrhi::CommandListHandle cmd = AcquireCommandList();
        ScopedCommandList scopedCmd{ cmd, "Streaming ResolveFeedback" };
        m_FeedbackManager->ResolveFeedback(cmd);
    }

    // -- Phase F: EndFrame --
    m_FeedbackManager->EndFrame();

    // The traversal has written this frame's group requests by now, so they can be copied out. The slot's event
    // makes the readback readable a couple of frames later without ever waiting for the GPU.
    if (m_GeometryStreaming)
    {
        nvrhi::CommandListHandle cmd = AcquireCommandList();
        ScopedCommandList scopedCmd{ cmd, "Cluster Stream Request Readback" };
        m_GeometryStreaming->PostRender(cmd);
    }
}

void Renderer::UploadDirtyInstanceTransforms()
{
    // Upload dirty instance transforms and reset the dirty range.
    // This must be called once per frame before renderers run (the TLAS rebuild
    // reads the RT instance descs written here).  The dirty range can be set by:
    //   � Scene::Update() animation evaluation (when m_EnableAnimations is true)
    //   � Manual scene mutations (node transforms, async mesh arrivals, tests)
    // It is intentionally outside the m_EnableAnimations guard so that manually-
    // set dirty ranges are always consumed regardless of animation state.
    if (!m_Scene.AreInstanceTransformsDirty())
        return;

    // SDL_Log("[Renderer] Uploading dirty instance range [%u, %u]",
    //     m_Scene.m_InstanceDirtyRange.first, m_Scene.m_InstanceDirtyRange.second);

    // Bounds-check: the dirty range must be a valid closed interval within m_InstanceData.
    // A common mistake is setting second = size() instead of size()-1 (off-by-one).
    SDL_assert(m_Scene.m_InstanceDirtyRange.first < (uint32_t)m_Scene.m_InstanceData.size() &&
        "UploadDirtyInstanceTransforms: dirty range first index is out of bounds for m_InstanceData");
    SDL_assert(m_Scene.m_InstanceDirtyRange.second < (uint32_t)m_Scene.m_InstanceData.size() &&
        "UploadDirtyInstanceTransforms: dirty range second index is out of bounds for m_InstanceData "
        "(common cause: setting second = size() instead of size()-1)");
    SDL_assert(m_Scene.m_InstanceDirtyRange.first <= m_Scene.m_InstanceDirtyRange.second &&
        "UploadDirtyInstanceTransforms: dirty range first > second despite AreInstanceTransformsDirty() == true");

    nvrhi::CommandListHandle cmd = AcquireCommandList();
    ScopedCommandList scopedCmd{ cmd, "Upload Dirty Instances" };
    uint32_t startIdx = m_Scene.m_InstanceDirtyRange.first;
    uint32_t count    = m_Scene.m_InstanceDirtyRange.second - startIdx + 1;

    // Verify the write will not overflow the GPU buffer.
    SDL_assert(m_Scene.m_InstanceDataBuffer &&
        "UploadDirtyInstanceTransforms: m_InstanceDataBuffer is null");
    SDL_assert((uint64_t)(startIdx + count) * sizeof(srrhi::PerInstanceData)
            <= m_Scene.m_InstanceDataBuffer->getDesc().byteSize &&
        "UploadDirtyInstanceTransforms: dirty range write would overflow m_InstanceDataBuffer � "
        "buffer was not resized after m_InstanceData grew");

    scopedCmd->writeBuffer(m_Scene.m_InstanceDataBuffer,
        &m_Scene.m_InstanceData[startIdx],
        count * sizeof(srrhi::PerInstanceData),
        startIdx * sizeof(srrhi::PerInstanceData));

    if (m_Scene.m_RTInstanceDescBuffer)
    {
        scopedCmd->writeBuffer(m_Scene.m_RTInstanceDescBuffer,
            &m_Scene.m_RTInstanceDescs[startIdx],
            count * sizeof(nvrhi::rt::InstanceDesc),
            startIdx * sizeof(nvrhi::rt::InstanceDesc));
    }

    // Always reset after upload so the range never persists into the next frame.
    m_Scene.m_InstanceDirtyRange = { UINT32_MAX, 0 };

    // Invariant: the dirty range must be clean immediately after this function.
    SDL_assert(!m_Scene.AreInstanceTransformsDirty() &&
        "Instance dirty range was not cleared after upload � stale dirty state will corrupt next frame");
}

void Renderer::UploadDirtyMaterialConstants()
{
    // Upload material constants for any materials whose dirty range is set and
    // reset the range to clean.  This is called once per frame from
    // RenderFrame() (main loop).
    //
    // Guard conditions (no-op if any fail):
    //   � m_MaterialConstantsBuffer must be non-null (scene loaded)
    //   � m_Materials must be non-empty
    //   � dirty range must be active (first <= second)
    if (!m_Scene.m_MaterialConstantsBuffer)
        return;
    if (m_Scene.m_Materials.empty())
        return;
    if (m_Scene.m_MaterialDirtyRange.first > m_Scene.m_MaterialDirtyRange.second)
        return;

    const uint32_t firstMat = m_Scene.m_MaterialDirtyRange.first;
    const uint32_t lastMat  = m_Scene.m_MaterialDirtyRange.second;
    const uint32_t count    = lastMat - firstMat + 1;

    // Bounds-check: the dirty range must be a valid closed interval within m_Materials.
    SDL_assert(firstMat < (uint32_t)m_Scene.m_Materials.size() &&
        "UploadDirtyMaterialConstants: dirty range first index is out of bounds for m_Materials");
    SDL_assert(lastMat < (uint32_t)m_Scene.m_Materials.size() &&
        "UploadDirtyMaterialConstants: dirty range last index is out of bounds for m_Materials "
        "(common cause: setting second = size() instead of size()-1)");

    // Verify the write will not overflow the GPU buffer.
    SDL_assert((uint64_t)(firstMat + count) * sizeof(srrhi::MaterialConstants)
            <= m_Scene.m_MaterialConstantsBuffer->getDesc().byteSize &&
        "UploadDirtyMaterialConstants: dirty range write would overflow m_MaterialConstantsBuffer");

    std::vector<srrhi::MaterialConstants> materialConstants(count);
    for (uint32_t i = 0; i < count; ++i)
        materialConstants[i] = MaterialConstantsFromMaterial(m_Scene.m_Materials[firstMat + i], m_Scene.m_Textures);

    nvrhi::CommandListHandle cmd = AcquireCommandList();
    ScopedCommandList scopedCmd{ cmd, "Upload Dirty Material Constants" };
    scopedCmd->writeBuffer(m_Scene.m_MaterialConstantsBuffer,
        materialConstants.data(),
        count * sizeof(srrhi::MaterialConstants),
        firstMat * sizeof(srrhi::MaterialConstants));

    // Always reset after upload so the range never persists into the next frame.
    m_Scene.m_MaterialDirtyRange = { UINT32_MAX, 0 };

    // Invariant: the dirty range must be clean immediately after this function.
    SDL_assert(m_Scene.m_MaterialDirtyRange.first > m_Scene.m_MaterialDirtyRange.second &&
        "UploadDirtyMaterialConstants: dirty range was not cleared after upload");
}

void Renderer::ApplyRenderingModeDefaults(RenderingMode mode)
{
    switch (mode)
    {
        case RenderingMode::Normal:
            m_EnableRTShadows = true;
            m_EnableReSTIRDI = true;
            m_IndirectLightingTechnique = srrhi::IndirectLightingMode::INDIRECT_LIGHTING_MODE_RESTIR_GI_SHARC;
            break;
        case RenderingMode::ReferencePathTracer:
            m_EnableRTShadows = true;
            m_EnableReSTIRDI = false;
            m_IndirectLightingTechnique = srrhi::IndirectLightingMode::INDIRECT_LIGHTING_MODE_NONE;
            break;
    }

    // The raster path leaves reduced cluster LODs in the TLAS instance descriptions; a mode that traces LOD 0 has to
    // be handed the acceleration structures the scene was built with.
    m_bRestoreLOD0TLAS = true;
}

void Renderer::UpdateOmmDebugTexture()
{
    if (m_OmmDebugMode != 1 || !m_bOmmDebugDirty)
        return;

    // The scene is still loading; the selection stays dirty so the next frame retries.
    if (m_Scene.m_Meshes.empty())
        return;

    m_bOmmDebugDirty = false;

    // Diagnostic: dump the classification of every mip the alpha chain provides. A mip generated without a
    // half-texel centre offset drifts sideways with each level, which shows up in these images directly.
    if (const int dumpPrimitive = Config::Get().m_OmmDumpMipsPrimitive; dumpPrimitive >= 0)
    {
        for (uint32_t mip = 0; mip < 16; ++mip)
        {
            OmmDebugTexelStats mipStats;
            if (!ClassifyPrimitiveAlpha(m_Scene, uint32_t(dumpPrimitive), mip, mipStats))
                break;

            const std::string path = (std::filesystem::path{ SDL_GetBasePath() } /
                ("omm_class_p" + std::to_string(dumpPrimitive) + "_mip" + std::to_string(mip) + ".png")).string();
            stbi_write_png(path.c_str(), int(mipStats.m_Width), int(mipStats.m_Height), 1, mipStats.m_Class.data(),
                           int(mipStats.m_Width));

            const double texels = double(mipStats.m_Width) * double(mipStats.m_Height);
            SDL_Log("[OMM] Dumped mip %u (%ux%u): %.1f%% opaque, %.1f%% transparent, %.1f%% mixed", mip,
                    mipStats.m_Width, mipStats.m_Height, 100.0 * mipStats.m_OpaqueCount / texels,
                    100.0 * mipStats.m_TransparentCount / texels, 100.0 * mipStats.m_MixedCount / texels);
        }

        return;
    }
    m_OmmDebugTexture = nullptr;

    if (!m_bEnableOmm)
        return;

    if (!ClassifyPrimitiveAlpha(m_Scene, uint32_t(Config::Get().m_OmmDebugPrimitive), uint32_t(Config::Get().m_OmmDebugMip), m_OmmDebugStats))
        return;

    // A 4096^2 classification is 64 MiB of RGBA8 and the view is never larger than a few hundred pixels, so the
    // upload is reduced by a whole-texel step. Any mixed texel in a block keeps the block mixed, which keeps the
    // boundary band visible at any reduction.
    constexpr uint32_t kMaxDimension = 2048;
    const uint32_t step = std::max(1u, (std::max(m_OmmDebugStats.m_Width, m_OmmDebugStats.m_Height) + kMaxDimension - 1) /
                                           kMaxDimension);
    const uint32_t outWidth = std::max(1u, m_OmmDebugStats.m_Width / step);
    const uint32_t outHeight = std::max(1u, m_OmmDebugStats.m_Height / step);

    std::vector<uint8_t> pixels(size_t(outWidth) * outHeight * 4);
    for (uint32_t y = 0; y < outHeight; ++y)
    {
        for (uint32_t x = 0; x < outWidth; ++x)
        {
            uint8_t texelClass = 1;
            for (uint32_t dy = 0; dy < step && texelClass != 2; ++dy)
            {
                for (uint32_t dx = 0; dx < step; ++dx)
                {
                    const uint32_t sx = std::min(x * step + dx, m_OmmDebugStats.m_Width - 1);
                    const uint32_t sy = std::min(y * step + dy, m_OmmDebugStats.m_Height - 1);
                    const uint8_t c = m_OmmDebugStats.m_Class[size_t(sy) * m_OmmDebugStats.m_Width + sx];
                    if (c == 2) { texelClass = 2; break; }
                    if (c == 0) texelClass = 0;
                }
            }

            // Opaque green, transparent red, mixed yellow. "Mixed only" is filtered here rather than in the
            // shader so the view needs no constants at all.
            uint8_t* pixel = pixels.data() + (size_t(y) * outWidth + x) * 4;
            if (m_bOmmShowOnlyMixed && texelClass != 2)
            {
                pixel[0] = 0; pixel[1] = 0; pixel[2] = 0; pixel[3] = 0;
                continue;
            }

            if (texelClass == 0)      { pixel[0] = 0;   pixel[1] = 200; pixel[2] = 0; }
            else if (texelClass == 1) { pixel[0] = 200; pixel[1] = 0;   pixel[2] = 0; }
            else                      { pixel[0] = 255; pixel[1] = 230; pixel[2] = 0; }
            pixel[3] = texelClass;
        }
    }

    nvrhi::TextureDesc desc;
    desc.width  = outWidth;
    desc.height = outHeight;
    desc.format = nvrhi::Format::RGBA8_UNORM;
    desc.dimension = nvrhi::TextureDimension::Texture2D;
    desc.initialState = nvrhi::ResourceStates::ShaderResource;
    desc.keepInitialState = true;
    desc.debugName = "OMM Debug Classification";
    m_OmmDebugTexture = m_RHI->m_NvrhiDevice->createTexture(desc);
    SDL_assert(m_OmmDebugTexture && "the OMM debug classification texture has to exist before it is written");

    nvrhi::CommandListHandle cmd = AcquireCommandList();
    ScopedCommandList scopedCmd{ cmd, "OMM Debug Classification" };
    cmd->writeTexture(m_OmmDebugTexture, 0, 0, pixels.data(), outWidth * 4);

    const double texels = double(m_OmmDebugStats.m_Width) * double(m_OmmDebugStats.m_Height);
    SDL_Log("[OMM] Debug view: primitive %d, mip %u, %ux%u -> %ux%u: %.1f%% opaque, %.1f%% transparent, %.1f%% mixed",
            Config::Get().m_OmmDebugPrimitive, Config::Get().m_OmmDebugMip, m_OmmDebugStats.m_Width, m_OmmDebugStats.m_Height, outWidth, outHeight,
            100.0 * m_OmmDebugStats.m_OpaqueCount / texels,
            100.0 * m_OmmDebugStats.m_TransparentCount / texels,
            100.0 * m_OmmDebugStats.m_MixedCount / texels);
}

void Renderer::WaitForGraphMemoryFrame()
{
    // GPU stall accounting for this frame; both this wait and ExecutePendingCommandLists add to it.
    m_ExecuteWaitTime = 0.0;

    if (!Config::Get().m_EnableFramePipelining)
        return;

    // The graph's transient heap sets alternate, so the set this frame allocates into was last written by the
    // frame kFramesInFlight ago. Compile() rebinds and may recreate resources in that memory, which is illegal
    // while the older submission is still reading it.
    FrameSubmission& submission = m_FrameSubmissions[m_FrameNumber % kFramesInFlight];
    if (submission.m_bPending)
    {
        PROFILE_SCOPED("WaitForGraphMemoryFrame");
        const uint64_t waitStartNs = SDL_GetTicksNS();
        m_RHI->m_NvrhiDevice->waitEventQuery(submission.m_Event.Get());
        m_ExecuteWaitTime = SDL_NS_TO_MS(static_cast<double>(SDL_GetTicksNS() - waitStartNs));
        submission.m_bPending = false;
        m_LastCompletedFrame = submission.m_Frame;
        m_bHasCompletedFrame = true;
    }

    // Timer queries from that submission are readable now. Anything newer belongs to a frame still in flight
    // and stays pending until its own wait resolves it.
    m_GpuPassTimers.Resolve(m_RHI->m_NvrhiDevice,
                            m_bHasCompletedFrame ? static_cast<uint32_t>(m_LastCompletedFrame + 1) : 0,
                            m_bHasCompletedFrame);

    // That older frame also used this back buffer: the swapchain has kFramesInFlight buffers and the index
    // alternates. If a swapchain recreation ever breaks the parity, fall back to a full sync for that frame.
    if (m_SwapChainImageIdx != m_FrameNumber % kFramesInFlight)
    {
        if (!m_bLoggedSwapchainParityMismatch)
        {
            SDL_Log("[FramePipeline] swapchain index %u does not match frame parity %u; falling back to waitForIdle",
                    m_SwapChainImageIdx, static_cast<uint32_t>(m_FrameNumber % kFramesInFlight));
            m_bLoggedSwapchainParityMismatch = true;
        }

        m_RHI->m_NvrhiDevice->waitForIdle();
        for (FrameSubmission& other : m_FrameSubmissions)
            other.m_bPending = false;
        const uint32_t frameIndex = m_GpuPassTimers.GetFrameIndex();
        m_GpuPassTimers.Resolve(m_RHI->m_NvrhiDevice, frameIndex > 0 ? frameIndex - 1 : 0, frameIndex > 0);
    }
}

void Renderer::ScheduleAndRunAllRenderers()
{
    PROFILE_FUNCTION();

    // Must precede Reset(): it may free heap blocks and drop physical handles, and the frame that owns the
    // set this frame will use must have finished executing first.
    WaitForGraphMemoryFrame();

    // `--relayout` is a one-shot request: hand it to the graph, which rebuilds the placement in Compile().
    if (Config::Get().m_bRelayout)
    {
        Config::Get().m_bRelayout = false;
        m_RenderGraph.RequestLayoutRebuild();
    }

    for (const std::shared_ptr<IRenderer>& renderer : m_Renderers)
    {
        renderer->m_bPassEnabled = false;
    }

    m_RenderGraph.SetOwnBarriers(Config::Get().m_bOwnRenderGraphBarriers);
    m_RenderGraph.Reset();

    m_RenderGraph.BeginSetup();

    if (m_Mode == RenderingMode::ReferencePathTracer)
    {
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("ClearRenderer"));
        // The path tracer traces the LOD 0 acceleration structures, and no other pass in this mode touches them:
        // this one exists so a mode switch can put the pre-patch instance descriptions back (see TLASRenderer).
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("TLASRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("PathTracerRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("HDRRenderer"));
    }
    else if (IsDebugViewActive())
    {
        ScheduleDebugView();
    }
    else
    {
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("ClearRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("OpaqueRenderer"));
        // The two-pass revival is its own pass so the graph can order the HZB build that reads the depth the
        // opaque pass wrote before this one writes it again.
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("ClusterRevivalRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("MaskedPassRenderer"));
        // The software raster runs on clusters the cull set aside for it, and its replay depth-tests
        // against everything both base-pass buckets wrote, so it belongs after them and before the resolve.
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("ComputeRasterRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("ComputeReplayRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("VisibilityResolveRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("HZBGeneratorPhase2"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("TLASRenderer"));
        // After the TLAS is current, and before SHARC and the deferred pass that multiply AO into the indirect light.
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("RTAORenderer"));
        // Both AO solutions write the same attachment; each gates itself on the selected technique, and RTAO
        // runs first so its debug-handle invalidation happens before CORTAO may declare it.
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("CortaoRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("SHARCRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("RTXDIRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("DeferredRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("SkyRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("TransparentPassRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("TAARenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("BloomRenderer"));
        m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("HDRRenderer"));
    }

    m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("TileResidencyDebugRenderer"));
    m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("OmmDebugRenderer"));
    m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer("ImGuiRenderer"));

    m_RenderGraph.EndSetup();

    // Compile render graph: compute lifetimes and allocate resources
    m_RenderGraph.Compile();
}

void Renderer::ScheduleDebugView()
{
    auto schedule = [this](const char* name) { m_RenderGraph.ScheduleRenderer(RendererRegistry::GetRenderer(name)); };

    // Geometry first: every debug view is read off the surfaces the base pass draws. TLAS and RTXDI stay in
    // the list but gate themselves -- IsReSTIRDIUsed() makes them participate for the ReGIR cell view, the
    // only view a ray-traced technique produces, and keeps them out of every other one.
    schedule("ClearRenderer");
    schedule("OpaqueRenderer");
    schedule("ClusterRevivalRenderer");
    schedule("MaskedPassRenderer");
    // The debug views read the same surfaces, so the software raster's clusters have to land in them too.
    schedule("ComputeRasterRenderer");
    schedule("ComputeReplayRenderer");
    // The visibility path's albedo comes out of the resolve rather than the raster, so a view that reads the
    // G-buffer has to run it; it gates itself on the same switch the raster does.
    schedule("VisibilityResolveRenderer");
    schedule("HZBGeneratorPhase2");
    schedule("TLASRenderer");
    // The RTAO views need geometry and a current TLAS, so the pass goes here and gates itself on its own view.
    schedule("RTAORenderer");
    schedule("CortaoRenderer");
    schedule("RTXDIRenderer");

    // Resolve the inspected property from the G-buffer and tonemap it, with TAA and bloom out of the way.
    schedule("DeferredRenderer");
    schedule("HDRRenderer");
}

float Renderer::GetTotalGpuTimeMs() const
{
    const uint32_t frame = m_GpuPassTimers.GetLastResolvedFrame();

    float total = 0.0f;
    for (const GpuPassTimers::Entry& entry : m_GpuPassTimers.GetEntries())
    {
        if (entry.m_Frame == frame && entry.m_Group.empty())
            total += entry.m_Milliseconds;
    }
    return total;
}

void Renderer::SetCameraFromSceneCamera(const Scene::Camera& sceneCam)
{
    if (sceneCam.m_NodeIndex >= 0 && sceneCam.m_NodeIndex < static_cast<int>(m_Scene.m_Nodes.size()))
    {
        const Matrix& worldTransform = m_Scene.m_Nodes[sceneCam.m_NodeIndex].m_WorldTransform;
        m_Scene.m_Camera.SetFromMatrix(worldTransform);

        ProjectionParams projection = sceneCam.m_Projection;
        if (const float fovDegrees = Config::Get().m_FovDegrees; fovDegrees > 0.0f)
        {
            projection.fovY = DirectX::XMConvertToRadians(fovDegrees);
        }
        m_Scene.m_Camera.SetProjection(projection);

        m_Scene.m_Camera.m_ExposureValue = sceneCam.m_ExposureValue;
        m_Scene.m_Camera.m_ExposureCompensation = sceneCam.m_ExposureCompensation;
        m_Scene.m_Camera.m_ExposureValueMin = sceneCam.m_ExposureValueMin;
        m_Scene.m_Camera.m_ExposureValueMax = sceneCam.m_ExposureValueMax;
    }
}

// Hash helper for BindingLayoutDesc
static size_t HashBindingLayoutDesc(const nvrhi::BindingLayoutDesc& d)
{
    size_t h = std::hash<uint32_t>()(static_cast<uint32_t>(d.visibility));
    h = h * 1315423911u + std::hash<uint32_t>()(d.registerSpace);
    h = h * 1315423911u + std::hash<uint32_t>()(d.registerSpaceIsDescriptorSet ? 1u : 0u);
    h = h * 1315423911u + std::hash<uint32_t>()(d.bindingOffsets.shaderResource);
    h = h * 1315423911u + std::hash<uint32_t>()(d.bindingOffsets.sampler);
    h = h * 1315423911u + std::hash<uint32_t>()(d.bindingOffsets.constantBuffer);
    h = h * 1315423911u + std::hash<uint32_t>()(d.bindingOffsets.unorderedAccess);
    for (const nvrhi::BindingLayoutItem& it : d.bindings)
    {
        // combine slot, type and size
        uint64_t v = (uint64_t(it.slot) << 32) | (uint64_t(it.type) << 16) | uint64_t(it.size);
        h = h * 1315423911u + std::hash<uint64_t>()(v);
    }
    return h;
}

static size_t HashBindlessLayoutDesc(const nvrhi::BindlessLayoutDesc& d)
{
    size_t h = std::hash<uint32_t>()(static_cast<uint32_t>(d.visibility));
    h = h * 1315423911u + std::hash<uint32_t>()(d.firstSlot);
    h = h * 1315423911u + std::hash<uint32_t>()(d.maxCapacity);
    h = h * 1315423911u + std::hash<uint32_t>()(static_cast<uint32_t>(d.layoutType));
    for (const nvrhi::BindingLayoutItem& it : d.registerSpaces)
    {
        // combine slot, type and size
        uint64_t v = (uint64_t(it.slot) << 32) | (uint64_t(it.type) << 16) | uint64_t(it.size);
        h = h * 1315423911u + std::hash<uint64_t>()(v);
    }
    return h;
}

static bool BindingLayoutDescEqual(const nvrhi::BindingLayoutDesc& a, const nvrhi::BindingLayoutDesc& b)
{
    if (a.visibility != b.visibility) return false;
    if (a.registerSpace != b.registerSpace) return false;
    if (a.registerSpaceIsDescriptorSet != b.registerSpaceIsDescriptorSet) return false;
    if (a.bindingOffsets.shaderResource != b.bindingOffsets.shaderResource) return false;
    if (a.bindingOffsets.sampler != b.bindingOffsets.sampler) return false;
    if (a.bindingOffsets.constantBuffer != b.bindingOffsets.constantBuffer) return false;
    if (a.bindingOffsets.unorderedAccess != b.bindingOffsets.unorderedAccess) return false;
    if (a.bindings.size() != b.bindings.size()) return false;
    for (size_t i = 0; i < a.bindings.size(); ++i)
    {
        if (a.bindings[i] != b.bindings[i])
            return false;
    }
    return true;
}

nvrhi::BindingLayoutHandle Renderer::GetOrCreateBindingLayoutFromBindingSetDesc(const nvrhi::BindingSetDesc& setDesc, uint32_t registerSpace)
{
    nvrhi::BindingLayoutDesc layoutDesc;
    layoutDesc.visibility = nvrhi::ShaderType::All;
    layoutDesc.registerSpace = registerSpace;
    layoutDesc.registerSpaceIsDescriptorSet = true;

    for (const nvrhi::BindingSetItem& item : setDesc.bindings)
    {
        nvrhi::BindingLayoutItem b{};
        b.slot = item.slot;
        b.type = item.type;
        if (item.type == nvrhi::ResourceType::PushConstants)
            b.size = uint16_t(item.range.byteSize);
        else
            b.size = 1;
        layoutDesc.bindings.push_back(b);
    }

    // Sort deterministically: slot then type
    std::sort(layoutDesc.bindings.begin(), layoutDesc.bindings.end(), [](const nvrhi::BindingLayoutItem& a, const nvrhi::BindingLayoutItem& b){
        if (a.slot != b.slot) return a.slot < b.slot;
        return a.type < b.type;
    });

    // Hash and lookup in cache
    const size_t h = HashBindingLayoutDesc(layoutDesc);

    std::lock_guard<std::mutex> lock(m_CacheMutex);

    auto cacheIt = m_BindingLayoutCache.find(h);
    if (cacheIt != m_BindingLayoutCache.end())
    {
        return cacheIt->second;
    }

    // Not found - create it and cache it
    nvrhi::BindingLayoutHandle handle = m_RHI->m_NvrhiDevice->createBindingLayout(layoutDesc);
    if (handle)
    {
        m_BindingLayoutCache.emplace(h, handle);
    }

    return handle;
}

nvrhi::BindingLayoutHandle Renderer::GetOrCreateBindlessLayout(const nvrhi::BindlessLayoutDesc& desc)
{
    SINGLE_THREAD_GUARD();

    // Hash and lookup in cache
    const size_t h = HashBindlessLayoutDesc(desc);
        auto cacheIt = m_BindingLayoutCache.find(h);
        if (cacheIt != m_BindingLayoutCache.end())
        {
            return cacheIt->second;
    }

    // Not found - create it and cache it
    nvrhi::BindingLayoutHandle handle = m_RHI->m_NvrhiDevice->createBindlessLayout(desc);
    if (handle)
    {
        m_BindingLayoutCache.emplace(h, handle);
    }

    return handle;
}

void Renderer::InitializeStaticBindlessTextures()
{
    static const uint32_t kInitialTextureCapacity = 1024;

    // Create bindless layout for static textures
    nvrhi::BindlessLayoutDesc bindlessDesc;
    bindlessDesc.visibility = nvrhi::ShaderType::All;
    bindlessDesc.maxCapacity = kInitialTextureCapacity; // Large capacity for many textures
    bindlessDesc.layoutType = nvrhi::BindlessLayoutDesc::LayoutType::MutableSrvUavCbv;

    m_StaticTextureBindingLayout = GetOrCreateBindlessLayout(bindlessDesc);
    if (!m_StaticTextureBindingLayout)
    {
        SDL_LOG_ASSERT_FAIL("Failed to create static bindless layout for textures", "[Renderer] Failed to create static bindless layout for textures");
        return;
    }

    // Create descriptor table
    m_StaticTextureDescriptorTable = m_RHI->m_NvrhiDevice->createDescriptorTable(m_StaticTextureBindingLayout);
    if (!m_StaticTextureDescriptorTable)
    {
        SDL_LOG_ASSERT_FAIL("Failed to create static texture descriptor table", "[Renderer] Failed to create static texture descriptor table");
        return;
    }

    m_RHI->m_NvrhiDevice->resizeDescriptorTable(m_StaticTextureDescriptorTable, bindlessDesc.maxCapacity, false);
    
    SDL_Log("[Renderer] Static bindless texture system initialized");
}

// ── Private helpers ─────────────────────────────────────────────────────────

uint32_t Renderer::WriteBindlessItem(const nvrhi::BindingSetItem& itemTemplate, const char* label)
{
    if (!m_StaticTextureDescriptorTable)
    {
        SDL_LOG_ASSERT_FAIL("Descriptor table not initialized", "[Renderer] WriteBindlessItem(%s): table not initialized", label);
        return UINT32_MAX;
    }

    SINGLE_THREAD_GUARD();

    const uint32_t index = m_NextTextureIndex++;
    nvrhi::BindingSetItem item = itemTemplate;
    item.slot = index;

    if (!m_RHI->m_NvrhiDevice->writeDescriptorTable(m_StaticTextureDescriptorTable, item))
    {
        SDL_LOG_ASSERT_FAIL("Failed to write descriptor table entry", "[Renderer] WriteBindlessItem(%s) failed at index %u", label, index);
        return UINT32_MAX;
    }
    return index;
}

void Renderer::FillUnusedBindlessSlots()
{
    const CommonResources& common = CommonResources::GetInstance();
    SDL_assert(common.DefaultTextureBlack && "the default textures have to exist before the fill");
    SDL_assert(common.LinearClamp && "the default samplers have to exist before the fill");

    uint32_t filledTextures = 0;
    if (m_StaticTextureDescriptorTable)
    {
        const uint32_t capacity = m_StaticTextureDescriptorTable->getCapacity();
        for (uint32_t index = m_NextTextureIndex; index < capacity; ++index)
        {
            const nvrhi::BindingSetItem item =
                nvrhi::BindingSetItem::Texture_SRV(index, common.DefaultTextureBlack);
            if (!m_RHI->m_NvrhiDevice->writeDescriptorTable(m_StaticTextureDescriptorTable, item))
            {
                SDL_LOG_ASSERT_FAIL("Failed to fill an unused bindless texture slot",
                                    "[Renderer] FillUnusedBindlessSlots: texture slot %u failed", index);
                break;
            }
            ++filledTextures;
        }
    }

    uint32_t filledSamplers = 0;
    if (m_StaticSamplerDescriptorTable)
    {
        const uint32_t capacity = m_StaticSamplerDescriptorTable->getCapacity();
        for (uint32_t index = 0; index < capacity; ++index)
        {
            // D3D12 has no null sampler, so the unused slots take the default linear clamp one.
            if (m_RegisteredSamplerIndices.contains(index))
                continue;

            const nvrhi::BindingSetItem item = nvrhi::BindingSetItem::Sampler(index, common.LinearClamp);
            if (!m_RHI->m_NvrhiDevice->writeDescriptorTable(m_StaticSamplerDescriptorTable, item))
            {
                SDL_LOG_ASSERT_FAIL("Failed to fill an unused bindless sampler slot",
                                    "[Renderer] FillUnusedBindlessSlots: sampler slot %u failed", index);
                break;
            }
            ++filledSamplers;
        }
    }

    SDL_Log("[Renderer] Bindless heaps: filled %u unused texture slot(s) and %u unused sampler slot(s)",
            filledTextures, filledSamplers);
}

void Renderer::WriteBindlessItemAtIndex(uint32_t index, const nvrhi::BindingSetItem& item, const char* label)
{
    if (!m_StaticTextureDescriptorTable)
    {
        SDL_LOG_ASSERT_FAIL("Descriptor table not initialized", "[Renderer] WriteBindlessItemAtIndex(%s): table not initialized", label);
        return;
    }

    SINGLE_THREAD_GUARD();

    if (!m_RHI->m_NvrhiDevice->writeDescriptorTable(m_StaticTextureDescriptorTable, item))
    {
        SDL_LOG_ASSERT_FAIL("Failed to write descriptor table entry", "[Renderer] WriteBindlessItemAtIndex(%s) failed at index %u", label, index);
        return;
    }
}

void Renderer::InitializeStaticBindlessSamplers()
{
    static const uint32_t kInitialSamplerCapacity = 128;

    // Create bindless layout for static samplers
    nvrhi::BindlessLayoutDesc bindlessDesc;
    bindlessDesc.visibility = nvrhi::ShaderType::All;
    bindlessDesc.maxCapacity = kInitialSamplerCapacity;
    bindlessDesc.layoutType = nvrhi::BindlessLayoutDesc::LayoutType::MutableSampler;

    m_StaticSamplerBindingLayout = GetOrCreateBindlessLayout(bindlessDesc);
    if (!m_StaticSamplerBindingLayout)
    {
        SDL_LOG_ASSERT_FAIL("Failed to create static bindless layout for samplers", "[Renderer] Failed to create static bindless layout for samplers");
        return;
    }

    // Create descriptor table
    m_StaticSamplerDescriptorTable = m_RHI->m_NvrhiDevice->createDescriptorTable(m_StaticSamplerBindingLayout);
    if (!m_StaticSamplerDescriptorTable)
    {
        SDL_LOG_ASSERT_FAIL("Failed to create static sampler descriptor table", "[Renderer] Failed to create static sampler descriptor table");
        return;
    }

    m_RHI->m_NvrhiDevice->resizeDescriptorTable(m_StaticSamplerDescriptorTable, bindlessDesc.maxCapacity, false);

    SDL_Log("[Renderer] Static bindless sampler system initialized");
}

void Renderer::RegisterSamplerAtIndex(uint32_t index, nvrhi::SamplerHandle sampler)
{
    SDL_assert(sampler != nullptr);
    SDL_assert(m_StaticSamplerDescriptorTable != nullptr);
    if (!sampler || !m_StaticSamplerDescriptorTable)
        return;

    SINGLE_THREAD_GUARD();

    const nvrhi::BindingSetItem item = nvrhi::BindingSetItem::Sampler(index, sampler);
    if (!m_RHI->m_NvrhiDevice->writeDescriptorTable(m_StaticSamplerDescriptorTable, item))
    {
        SDL_LOG_ASSERT_FAIL("Failed to register sampler in global descriptor table", "[Renderer] Failed to register sampler at index %u", index);
        return;
    }
    m_RegisteredSamplerIndices.insert(index);
    //SDL_Log("[Renderer] Registered sampler at index %u", index);
}

void Renderer::HashPipelineCommonState(size_t& h, const nvrhi::RenderState& renderState, const nvrhi::FramebufferInfoEx& fbInfo, const nvrhi::BindingLayoutVector& bindingLayouts)
{
    // Raster State
    const nvrhi::RasterState& rs = renderState.rasterState;
    h = h * 1099511628211u + std::hash<int>()((int)rs.fillMode);
    h = h * 1099511628211u + std::hash<int>()((int)rs.cullMode);
    h = h * 1099511628211u + std::hash<bool>()(rs.frontCounterClockwise);
    h = h * 1099511628211u + std::hash<int>()(rs.depthBias);
    h = h * 1099511628211u + std::hash<float>()(rs.slopeScaledDepthBias);
    h = h * 1099511628211u + std::hash<bool>()(rs.depthClipEnable);
    h = h * 1099511628211u + std::hash<bool>()(rs.scissorEnable);
    h = h * 1099511628211u + std::hash<bool>()(rs.multisampleEnable);
    h = h * 1099511628211u + std::hash<bool>()(rs.conservativeRasterEnable);

    // Depth Stencil State
    const nvrhi::DepthStencilState& dss = renderState.depthStencilState;
    h = h * 1099511628211u + std::hash<bool>()(dss.depthTestEnable);
    h = h * 1099511628211u + std::hash<bool>()(dss.depthWriteEnable);
    h = h * 1099511628211u + std::hash<int>()((int)dss.depthFunc);
    h = h * 1099511628211u + std::hash<bool>()(dss.stencilEnable);
    h = h * 1099511628211u + std::hash<uint32_t>()(dss.stencilReadMask);
    h = h * 1099511628211u + std::hash<uint32_t>()(dss.stencilWriteMask);

    // Blend State
    const nvrhi::BlendState& bs = renderState.blendState;
    h = h * 1099511628211u + std::hash<bool>()(bs.alphaToCoverageEnable);
    for (const nvrhi::BlendState::RenderTarget& target : bs.targets)
    {
        h = h * 1099511628211u + std::hash<bool>()(target.blendEnable);
        h = h * 1099511628211u + std::hash<int>()((int)target.srcBlend);
        h = h * 1099511628211u + std::hash<int>()((int)target.destBlend);
        h = h * 1099511628211u + std::hash<int>()((int)target.blendOp);
        h = h * 1099511628211u + std::hash<int>()((int)target.srcBlendAlpha);
        h = h * 1099511628211u + std::hash<int>()((int)target.destBlendAlpha);
        h = h * 1099511628211u + std::hash<int>()((int)target.blendOpAlpha);
        h = h * 1099511628211u + std::hash<int>()((int)target.colorWriteMask);
    }

    // Framebuffer Info
    h = h * 1099511628211u + std::hash<int>()((int)fbInfo.depthFormat);
    for (nvrhi::Format format : fbInfo.colorFormats)
    {
        h = h * 1099511628211u + std::hash<int>()((int)format);
    }
    h = h * 1099511628211u + std::hash<uint32_t>()(fbInfo.sampleCount);

    // Binding Layouts
    for (const nvrhi::BindingLayoutHandle& bl : bindingLayouts)
    {
        h = h * 1099511628211u + std::hash<const void*>()(bl.Get());
    }
}

nvrhi::GraphicsPipelineHandle Renderer::GetOrCreateGraphicsPipeline(const nvrhi::GraphicsPipelineDesc& pipelineDesc, const nvrhi::FramebufferInfoEx& fbInfo)
{
    // Hash shaders and input-related properties
    size_t h = 1469598103934665603ull;
    h = h * 1099511628211u + std::hash<const void*>()(pipelineDesc.VS.Get());
    h = h * 1099511628211u + std::hash<const void*>()(pipelineDesc.PS.Get());
    h = h * 1099511628211u + std::hash<const void*>()(pipelineDesc.HS.Get());
    h = h * 1099511628211u + std::hash<const void*>()(pipelineDesc.DS.Get());
    h = h * 1099511628211u + std::hash<const void*>()(pipelineDesc.GS.Get());
    h = h * 1099511628211u + std::hash<const void*>()(pipelineDesc.inputLayout.Get());
    h = h * 1099511628211u + std::hash<int>()(static_cast<int>(pipelineDesc.primType));
    h = h * 1099511628211u + std::hash<uint32_t>()(pipelineDesc.patchControlPoints);
    
    // Hash common state: RenderState, FramebufferInfo, BindingLayouts
    HashPipelineCommonState(h, pipelineDesc.renderState, fbInfo, pipelineDesc.bindingLayouts);

    std::lock_guard<std::mutex> lock(m_CacheMutex);

    auto it = m_GraphicsPipelineCache.find(h);
    if (it != m_GraphicsPipelineCache.end())
        return it->second;

    // SDL_Log("[Pipeline Cache] Creating new graphics pipeline (hash=%zu)", h);

    // Create pipeline and cache it
    nvrhi::GraphicsPipelineHandle pipeline = m_RHI->m_NvrhiDevice->createGraphicsPipeline(pipelineDesc, fbInfo);
    SDL_assert(pipeline && "Failed to create graphics pipeline");
    if (pipeline)
    {
        m_GraphicsPipelineCache.emplace(h, pipeline);
    }

    return pipeline;
}

nvrhi::MeshletPipelineHandle Renderer::GetOrCreateMeshletPipeline(const nvrhi::MeshletPipelineDesc& pipelineDesc, const nvrhi::FramebufferInfoEx& fbInfo)
{
    // Hash shaders and meshlet-specific properties
    size_t h = 1469598103934665603ull;
    h = h * 1099511628211u + std::hash<const void*>()(pipelineDesc.AS.Get());
    h = h * 1099511628211u + std::hash<const void*>()(pipelineDesc.MS.Get());
    h = h * 1099511628211u + std::hash<const void*>()(pipelineDesc.PS.Get());
    h = h * 1099511628211u + std::hash<int>()(static_cast<int>(pipelineDesc.primType));

    // Hash common state: RenderState, FramebufferInfo, BindingLayouts
    HashPipelineCommonState(h, pipelineDesc.renderState, fbInfo, pipelineDesc.bindingLayouts);

    std::lock_guard<std::mutex> lock(m_CacheMutex);

    auto it = m_MeshletPipelineCache.find(h);
    if (it != m_MeshletPipelineCache.end())
        return it->second;

    // SDL_Log("[Pipeline Cache] Creating new meshlet pipeline (hash=%zu)", h);

    // Create pipeline and cache it
    nvrhi::MeshletPipelineHandle pipeline = m_RHI->m_NvrhiDevice->createMeshletPipeline(pipelineDesc, fbInfo);
    SDL_assert(pipeline && "Failed to create meshlet pipeline");
    if (pipeline)
    {
        m_MeshletPipelineCache.emplace(h, pipeline);
    }

    return pipeline;
}

nvrhi::ComputePipelineHandle Renderer::GetOrCreateComputePipeline(nvrhi::ShaderHandle shader, const nvrhi::BindingLayoutVector& bindingLayouts)
{
    // Hash relevant pipeline properties: CS shader handle, binding layout pointers
    size_t h = 1469598103934665603ull;
    h = h * 1099511628211u + std::hash<const void*>()(shader.Get());
    for (const nvrhi::BindingLayoutHandle& layout : bindingLayouts)
    {
        h = h * 1099511628211u + std::hash<const void*>()(layout.Get());
    }

    std::lock_guard<std::mutex> lock(m_CacheMutex);

    auto it = m_ComputePipelineCache.find(h);
    if (it != m_ComputePipelineCache.end())
        return it->second;

    // SDL_Log("[Pipeline Cache] Creating new compute pipeline (hash=%zu)", h);

    // Create pipeline and cache it
    nvrhi::ComputePipelineDesc desc;
    desc.CS = shader;
    desc.bindingLayouts = bindingLayouts;
    nvrhi::ComputePipelineHandle pipeline = m_RHI->m_NvrhiDevice->createComputePipeline(desc);
    SDL_assert(pipeline && "Failed to create compute pipeline");
    if (pipeline)
    {
        m_ComputePipelineCache.emplace(h, pipeline);
    }

    return pipeline;
}

void Renderer::AddFullScreenPass(const RenderPassParams& params)
{
    SDL_assert(params.shaderID != UINT32_MAX);

    PROFILE_FUNCTION();
    const std::string_view profileName = ShaderID::ENTRIES[params.shaderID].key;
    PROFILE_GPU_SCOPED(profileName, params.commandList);

    nvrhi::MeshletPipelineDesc desc;
    desc.MS = GetShaderHandle(ShaderID::FULLSCREEN_MSMAIN);
    desc.PS = GetShaderHandle(params.shaderID);

    std::vector<nvrhi::BindingSetHandle> bindingSets;

    const nvrhi::BindingLayoutHandle layout = GetOrCreateBindingLayoutFromBindingSetDesc(params.bindingSetDesc, params.registerSpace);
    const nvrhi::BindingSetHandle bindingSet = m_RHI->m_NvrhiDevice->createBindingSet(params.bindingSetDesc, layout);

    desc.bindingLayouts.push_back(layout);
    bindingSets.push_back(bindingSet);

    for (const RenderPassParams::BindingSetDescAndRegisterSpace& bsetAndSpace : params.additionalBindingSets)
    {
        const nvrhi::BindingLayoutHandle additionalLayout = GetOrCreateBindingLayoutFromBindingSetDesc(bsetAndSpace.bindingSetDesc, bsetAndSpace.registerSpace);
        const nvrhi::BindingSetHandle additionalBindingSet = m_RHI->m_NvrhiDevice->createBindingSet(bsetAndSpace.bindingSetDesc, additionalLayout);

        desc.bindingLayouts.push_back(additionalLayout);
        bindingSets.push_back(additionalBindingSet);
    }

    if (params.bIncludeBindlessResources)
    {
        desc.bindingLayouts.push_back(GetStaticTextureBindingLayout());
        bindingSets.push_back(GetStaticTextureDescriptorTable());

        desc.bindingLayouts.push_back(GetStaticSamplerBindingLayout());
        bindingSets.push_back(GetStaticSamplerDescriptorTable());
    }

    desc.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
    desc.renderState.depthStencilState = params.depthStencilState ? *params.depthStencilState : CommonResources::GetInstance().DepthDisabled;
    if (params.blendState)
        desc.renderState.blendState.targets[0] = *params.blendState;

    nvrhi::MeshletPipelineHandle pipeline = GetOrCreateMeshletPipeline(desc, params.framebuffer->getFramebufferInfo());

    nvrhi::MeshletState state;
    if (params.depthStencilState)
    {
        state.dynamicStencilRefValue = params.depthStencilState->stencilRefValue;
    }
    state.pipeline = pipeline;
    for (const nvrhi::BindingSetHandle& bindingSet : bindingSets)
    {
        state.bindings.push_back(bindingSet.Get());
    }
    state.framebuffer = params.framebuffer;

    const nvrhi::FramebufferDesc& fbDesc = params.framebuffer->getDesc();
    nvrhi::TextureDesc texDesc = fbDesc.colorAttachments[0].texture->getDesc();
    uint32_t mipLevel = fbDesc.colorAttachments[0].subresources.baseMipLevel;
    uint32_t width = std::max(1u, texDesc.width >> mipLevel);
    uint32_t height = std::max(1u, texDesc.height >> mipLevel);

    // A pass that draws an overlay covers only its own rectangle; everything else covers the whole attachment.
    const nvrhi::Viewport viewport = params.viewport ? *params.viewport
                                                     : nvrhi::Viewport(0, (float)width, 0, (float)height, 0, 1);

    state.viewport.viewports.push_back(viewport);
    state.viewport.scissorRects.push_back(nvrhi::Rect((int)viewport.minX, (int)viewport.maxX,
                                                      (int)viewport.minY, (int)viewport.maxY));

    params.commandList->setMeshletState(state);
    if (params.pushConstants && params.pushConstantsSize > 0)
    {
        params.commandList->setPushConstants(params.pushConstants, params.pushConstantsSize);
    }
    params.commandList->dispatchMesh(1, 1, 1);

    ValidatePassAccess(params);
}

void Renderer::AddComputePass(const RenderPassParams& params)
{
    SDL_assert(params.shaderID != UINT32_MAX);

    PROFILE_FUNCTION();
    const std::string_view profileName = ShaderID::ENTRIES[params.shaderID].key;
    PROFILE_GPU_SCOPED(profileName, params.commandList);

    nvrhi::BindingLayoutVector layouts;
    std::vector<nvrhi::BindingSetHandle> bindingSets;

    const nvrhi::BindingLayoutHandle layout = GetOrCreateBindingLayoutFromBindingSetDesc(params.bindingSetDesc, params.registerSpace);
    const nvrhi::BindingSetHandle bindingSet = m_RHI->m_NvrhiDevice->createBindingSet(params.bindingSetDesc, layout);

    layouts.push_back(layout);
    bindingSets.push_back(bindingSet);

    for (const RenderPassParams::BindingSetDescAndRegisterSpace& bsetAndSpace : params.additionalBindingSets)
    {
        const nvrhi::BindingLayoutHandle additionalLayout = GetOrCreateBindingLayoutFromBindingSetDesc(bsetAndSpace.bindingSetDesc, bsetAndSpace.registerSpace);
        const nvrhi::BindingSetHandle additionalBindingSet = m_RHI->m_NvrhiDevice->createBindingSet(bsetAndSpace.bindingSetDesc, additionalLayout);

        layouts.push_back(additionalLayout);
        bindingSets.push_back(additionalBindingSet);
    }

    if (params.bIncludeBindlessResources)
    {
        layouts.push_back(GetStaticTextureBindingLayout());
        bindingSets.push_back(GetStaticTextureDescriptorTable());

        layouts.push_back(GetStaticSamplerBindingLayout());
        bindingSets.push_back(GetStaticSamplerDescriptorTable());
    }

    nvrhi::ComputeState state;
    const nvrhi::ShaderHandle computeShader = GetShaderHandle(params.shaderID);
    // Ray-query opacity micromaps would be opted into here with the pre-SM6.9 pipeline flag
    // (ComputePipelineDesc::allowOpacityMicromaps). It cannot be used on this machine: the D3D12 runtime installed
    // here (D3D12Core 10.0.26100.9818) predates the spec revision that introduced the flag (DXR v1.47, 2026-08),
    // and CreateComputePipelineState returns E_INVALIDARG for every pipeline that sets it - whatever its shaders,
    // including passes that do trace scene rays. Inline ray queries therefore stay OMM-unaware and the micromaps
    // built at load time have no effect on traversal until an Agility SDK ships a newer D3D12Core.
    state.pipeline = GetOrCreateComputePipeline(computeShader, layouts);
    for (const nvrhi::BindingSetHandle& bindingSet : bindingSets)
    {
        state.bindings.push_back(bindingSet.Get());
    }

    if (params.dispatchParams.indirectBuffer)
    {
        state.indirectParams = params.dispatchParams.indirectBuffer;
    }

    params.commandList->setComputeState(state);

    if (params.pushConstants && params.pushConstantsSize > 0)
    {
        params.commandList->setPushConstants(params.pushConstants, params.pushConstantsSize);
    }

    if (!params.dispatchParams.indirectBuffer)
    {
        params.commandList->dispatch(params.dispatchParams.x, params.dispatchParams.y, params.dispatchParams.z);
    }
    else
    {
        params.commandList->dispatchIndirect(params.dispatchParams.indirectOffsetBytes);
    }

    ValidatePassAccess(params);
}

void Renderer::ValidatePassAccess(const RenderPassParams& params) const
{
    if (!Config::Get().m_bStrictRenderGraphAccess)
        return;

    std::vector<RenderGraph::UsedResource> used;
    used.reserve(params.bindingSetDesc.bindings.size() + 4);

    auto addBindings = [&used](const nvrhi::BindingSetDesc& desc)
    {
        for (const nvrhi::BindingSetItem& item : desc.bindings)
        {
            switch (item.type)
            {
            // A UAV is read-write, but what the graph needs from it is the write: a pass that declares a write is
            // also allowed to read it later in the frame's lifetime order.
            case nvrhi::ResourceType::Texture_UAV:
            case nvrhi::ResourceType::TypedBuffer_UAV:
            case nvrhi::ResourceType::StructuredBuffer_UAV:
            case nvrhi::ResourceType::RawBuffer_UAV:
            case nvrhi::ResourceType::SamplerFeedbackTexture_UAV:
                used.push_back({ item.resourceHandle, nvrhi::ResourceStates::UnorderedAccess });
                break;

            case nvrhi::ResourceType::Texture_SRV:
            case nvrhi::ResourceType::TypedBuffer_SRV:
            case nvrhi::ResourceType::StructuredBuffer_SRV:
            case nvrhi::ResourceType::RawBuffer_SRV:
            case nvrhi::ResourceType::ConstantBuffer:
            case nvrhi::ResourceType::VolatileConstantBuffer:
                used.push_back({ item.resourceHandle, nvrhi::ResourceStates::ShaderResource });
                break;

            default:
                // Samplers, the acceleration structure and push constants are not graph transients.
                break;
            }
        }
    };

    addBindings(params.bindingSetDesc);
    for (const RenderPassParams::BindingSetDescAndRegisterSpace& extra : params.additionalBindingSets)
        addBindings(extra.bindingSetDesc);

    if (params.framebuffer)
    {
        // An attachment is written unless the framebuffer marks it read-only, which is where a depth buffer that is
        // only sampled (and stencil-tested) goes.
        const nvrhi::FramebufferDesc& framebufferDesc = params.framebuffer->getDesc();
        for (const nvrhi::FramebufferAttachment& attachment : framebufferDesc.colorAttachments)
        {
            if (attachment.texture)
                used.push_back({ attachment.texture, attachment.isReadOnly ? nvrhi::ResourceStates::ShaderResource
                                                                          : nvrhi::ResourceStates::RenderTarget });
        }
        if (framebufferDesc.depthAttachment.texture)
            used.push_back({ framebufferDesc.depthAttachment.texture,
                             framebufferDesc.depthAttachment.isReadOnly ? nvrhi::ResourceStates::DepthRead
                                                                        : nvrhi::ResourceStates::DepthWrite });
    }

    if (params.dispatchParams.indirectBuffer)
        used.push_back({ params.dispatchParams.indirectBuffer.Get(), nvrhi::ResourceStates::IndirectArgument });

    g_Renderer.m_RenderGraph.ValidateActualAccess(used);
}

void Renderer::GenerateMipsUsingSPD(nvrhi::TextureHandle texture, nvrhi::BufferHandle spdAtomicCounter, nvrhi::CommandListHandle commandList, const char* markerName, uint32_t reductionType)
{
    PROFILE_FUNCTION();
    PROFILE_GPU_SCOPED(markerName, commandList);
    nvrhi::utils::ScopedMarker spdMarker{ commandList, markerName };

    const nvrhi::FormatInfo& formatInfo = nvrhi::getFormatInfo(texture->getDesc().format);
    // 4 channels (RGBA) must be averaged independently.
    const uint32_t numChannels = formatInfo.hasAlpha ? 4 : (formatInfo.hasBlue ? 3 : 1);

    const uint32_t numMips = texture->getDesc().mipLevels;

    // We generate mips 1..N. SPD will be configured to take mip 0 as source.
    // So SPD "mips" count is numMips - 1. 
    // Note: SPD refers to how many downsample steps to take.
    const uint32_t spdmips = numMips - 1;

    FfxUInt32x2 dispatchThreadGroupCountXY;
    FfxUInt32x2 workGroupOffset;
    FfxUInt32x2 numWorkGroupsAndMips;
    FfxUInt32x4 rectInfo = { 0, 0, texture->getDesc().width, texture->getDesc().height };

    ffxSpdSetup(dispatchThreadGroupCountXY, workGroupOffset, numWorkGroupsAndMips, rectInfo, spdmips);

    const uint32_t arraySize = texture->getDesc().arraySize;
    const bool bIsArray = (arraySize > 1);

    // For Texture2DArray inputs use the SPD_ARRAY permutation: a single dispatch
    // processes all slices in a loop inside the shader. Each slice has its own
    // atomic counter element (buffer must have arraySize elements).
    // For plain Texture2D inputs use the standard permutation — unchanged behaviour.
    uint32_t spdShaderID;
    
    if (bIsArray)
    {
        if (numChannels == 4)
        {
            spdShaderID = ShaderID::SPD_SPD_CSMAIN_SPD_ARRAY_1_SPD_NUM_CHANNELS_4;
        }
        else if (numChannels == 3)
        {
            spdShaderID = ShaderID::SPD_SPD_CSMAIN_SPD_ARRAY_1_SPD_NUM_CHANNELS_3;
        }
        else
        {
            spdShaderID = ShaderID::SPD_SPD_CSMAIN_SPD_ARRAY_1_SPD_NUM_CHANNELS_1;
        }
    }
    else
    {
        if (numChannels == 4)
        {
            spdShaderID = ShaderID::SPD_SPD_CSMAIN_SPD_ARRAY_0_SPD_NUM_CHANNELS_4;
        }
        else if (numChannels == 3)
        {
            spdShaderID = ShaderID::SPD_SPD_CSMAIN_SPD_ARRAY_0_SPD_NUM_CHANNELS_3;
        }
        else
        {
            spdShaderID = ShaderID::SPD_SPD_CSMAIN_SPD_ARRAY_0_SPD_NUM_CHANNELS_1;
        }
    }

    commandList->clearBufferUInt(spdAtomicCounter, 0);

    nvrhi::BindingSetDesc bindingSetDesc;
    uint32_t pushConstantBytes;

    if (bIsArray)
    {
        nvrhi::TextureHandle dummy = CommonResources::GetInstance().DummyUAVTextureArray;
        srrhi::SpdArrayInputs inputs;
        inputs.m_SpdConstants.SetMips(numWorkGroupsAndMips[1]);
        inputs.m_SpdConstants.SetNumWorkGroups(numWorkGroupsAndMips[0]);
        inputs.m_SpdConstants.SetWorkGroupOffset(Vector2U{ workGroupOffset[0], workGroupOffset[1] });
        inputs.m_SpdConstants.SetReductionType(reductionType);
        inputs.m_SpdConstants.SetNumSlices(arraySize);
        inputs.SetAtomicCounter(spdAtomicCounter);
        inputs.SetMip0(texture, 0, 1, 0, -1);
        inputs.SetOut1(numMips > 1 ? texture : dummy, numMips > 1 ? 1 : 0, 0, -1);
        inputs.SetOut2(numMips > 2 ? texture : dummy, numMips > 2 ? 2 : 0, 0, -1);
        inputs.SetOut3(numMips > 3 ? texture : dummy, numMips > 3 ? 3 : 0, 0, -1);
        inputs.SetOut4(numMips > 4 ? texture : dummy, numMips > 4 ? 4 : 0, 0, -1);
        inputs.SetOut5(numMips > 5 ? texture : dummy, numMips > 5 ? 5 : 0, 0, -1);
        inputs.SetOut6(numMips > 6 ? texture : dummy, numMips > 6 ? 6 : 0, 0, -1);
        inputs.SetOut7(numMips > 7 ? texture : dummy, numMips > 7 ? 7 : 0, 0, -1);
        inputs.SetOut8(numMips > 8 ? texture : dummy, numMips > 8 ? 8 : 0, 0, -1);
        inputs.SetOut9(numMips > 9 ? texture : dummy, numMips > 9 ? 9 : 0, 0, -1);
        inputs.SetOut10(numMips > 10 ? texture : dummy, numMips > 10 ? 10 : 0, 0, -1);
        inputs.SetOut11(numMips > 11 ? texture : dummy, numMips > 11 ? 11 : 0, 0, -1);
        inputs.SetOut12(numMips > 12 ? texture : dummy, numMips > 12 ? 12 : 0, 0, -1);
        bindingSetDesc = CreateBindingSetDesc(inputs);
        pushConstantBytes = srrhi::SpdArrayInputs::PushConstantBytes;
    }
    else
    {
        nvrhi::TextureHandle dummy = CommonResources::GetInstance().DummyUAVTexture;
        srrhi::SpdInputs inputs;
        inputs.m_SpdConstants.SetMips(numWorkGroupsAndMips[1]);
        inputs.m_SpdConstants.SetNumWorkGroups(numWorkGroupsAndMips[0]);
        inputs.m_SpdConstants.SetWorkGroupOffset(Vector2U{ workGroupOffset[0], workGroupOffset[1] });
        inputs.m_SpdConstants.SetReductionType(reductionType);
        inputs.m_SpdConstants.SetNumSlices(arraySize);
        inputs.SetAtomicCounter(spdAtomicCounter);
        inputs.SetMip0(texture, 0, 1);
        inputs.SetOut1(numMips > 1 ? texture : dummy, numMips > 1 ? 1 : 0);
        inputs.SetOut2(numMips > 2 ? texture : dummy, numMips > 2 ? 2 : 0);
        inputs.SetOut3(numMips > 3 ? texture : dummy, numMips > 3 ? 3 : 0);
        inputs.SetOut4(numMips > 4 ? texture : dummy, numMips > 4 ? 4 : 0);
        inputs.SetOut5(numMips > 5 ? texture : dummy, numMips > 5 ? 5 : 0);
        inputs.SetOut6(numMips > 6 ? texture : dummy, numMips > 6 ? 6 : 0);
        inputs.SetOut7(numMips > 7 ? texture : dummy, numMips > 7 ? 7 : 0);
        inputs.SetOut8(numMips > 8 ? texture : dummy, numMips > 8 ? 8 : 0);
        inputs.SetOut9(numMips > 9 ? texture : dummy, numMips > 9 ? 9 : 0);
        inputs.SetOut10(numMips > 10 ? texture : dummy, numMips > 10 ? 10 : 0);
        inputs.SetOut11(numMips > 11 ? texture : dummy, numMips > 11 ? 11 : 0);
        inputs.SetOut12(numMips > 12 ? texture : dummy, numMips > 12 ? 12 : 0);
        bindingSetDesc = CreateBindingSetDesc(inputs);
        pushConstantBytes = srrhi::SpdInputs::PushConstantBytes;
    }

    // pushConstants pointer: both SpdInputs and SpdArrayInputs have the same SpdConstants layout
    // at the same offset (first member), so we can read it back from the binding set desc indirectly.
    // Instead, re-build a local constants struct for the push constant pointer.
    srrhi::SpdConstants pushConsts;
    pushConsts.SetMips(numWorkGroupsAndMips[1]);
    pushConsts.SetNumWorkGroups(numWorkGroupsAndMips[0]);
    pushConsts.SetWorkGroupOffset(Vector2U{ workGroupOffset[0], workGroupOffset[1] });
    pushConsts.SetReductionType(reductionType);
    pushConsts.SetNumSlices(arraySize);

    Renderer::RenderPassParams params{
        .commandList = commandList,
        .shaderID = spdShaderID,
        .bindingSetDesc = bindingSetDesc,
        .pushConstants = &pushConsts,
        .pushConstantsSize = pushConstantBytes,
        .dispatchParams = { .x = dispatchThreadGroupCountXY[0], .y = dispatchThreadGroupCountXY[1], .z = 1 }
    };

    AddComputePass(params);
}

nvrhi::CommandListHandle Renderer::AcquireCommandList(bool bImmediatelyQueue)
{
    PROFILE_FUNCTION();
    SINGLE_THREAD_GUARD();

    nvrhi::CommandListHandle handle;

    if (!m_CommandListFreeList.empty())
    {
        handle = m_CommandListFreeList.back();
        m_CommandListFreeList.pop_back();
    }
    else
    {
        const nvrhi::CommandListParameters params{ .enableImmediateExecution = false, .queueType = nvrhi::CommandQueue::Graphics };
        handle = m_RHI->m_NvrhiDevice->createCommandList(params);
    }

    SDL_assert(handle && "Failed to acquire command list");

    if (bImmediatelyQueue)
    {
        m_PendingCommandLists.push_back(handle);
    }

    return handle;
}

void Renderer::CopyClusterCountersForPanel(nvrhi::BufferHandle counters, nvrhi::CommandListHandle commandList, uint32_t bucketIndex)
{
    SDL_assert(counters != nullptr);
    SDL_assert(bucketIndex < Scene::kClusterBucketCount);

    ClusterCountersReadback& readback = m_ClusterCountersReadback[bucketIndex];
    const uint32_t writeIndex = m_FrameNumber % kClusterCounterReadbackBuffers;

    if (!readback.m_PanelStaging[writeIndex])
    {
        nvrhi::BufferDesc desc;
        desc.byteSize = sizeof(srrhi::ClusterCounters);
        desc.structStride = sizeof(srrhi::ClusterCounters);
        desc.cpuAccess = nvrhi::CpuAccessMode::Read;
        desc.debugName = bucketIndex == Scene::kClusterBucketOpaque ? "ClusterCountersPanelOpaque"
                       : bucketIndex == Scene::kClusterBucketMasked ? "ClusterCountersPanelMasked"
                       : "ClusterCountersPanelTransparent";
        readback.m_PanelStaging[writeIndex] = m_RHI->m_NvrhiDevice->createBuffer(desc);
        readback.m_PanelEvent[writeIndex] = m_RHI->m_NvrhiDevice->createEventQuery();
    }

    commandList->copyBuffer(readback.m_PanelStaging[writeIndex], 0, counters, 0, sizeof(srrhi::ClusterCounters));

    // The value is read a frame later, after the submission that wrote it has been signalled, so the frame that
    // is being measured never waits for it.
    SignalEventAfterFrame(readback.m_PanelEvent[writeIndex]);
}

void Renderer::PollClusterCounters()
{
    for (uint32_t bucketIndex = 0; bucketIndex < Scene::kClusterBucketCount; ++bucketIndex)
    {
        ClusterCountersReadback& readback = m_ClusterCountersReadback[bucketIndex];

        // The other half of the double buffer: this frame writes one, the previous frame's copy becomes readable.
        const uint32_t readIndex = (m_FrameNumber + 1) % kClusterCounterReadbackBuffers;
        if (!readback.m_PanelEvent[readIndex] ||
            !m_RHI->m_NvrhiDevice->pollEventQuery(readback.m_PanelEvent[readIndex].Get()))
        {
            continue;
        }

        const void* data = m_RHI->m_NvrhiDevice->mapBuffer(readback.m_PanelStaging[readIndex], nvrhi::CpuAccessMode::Read);
        SDL_assert(data != nullptr);
        if (data == nullptr)
            continue;

        memcpy(&readback.m_Latest, data, sizeof(readback.m_Latest));
        readback.m_bHasLatest = true;
        m_RHI->m_NvrhiDevice->unmapBuffer(readback.m_PanelStaging[readIndex]);
    }
}

const srrhi::ClusterCounters& Renderer::GetClusterCounters(uint32_t bucketIndex) const
{
    SDL_assert(bucketIndex < Scene::kClusterBucketCount);
    return m_ClusterCountersReadback[bucketIndex].m_Latest;
}

bool Renderer::ClusterCountersValid(uint32_t bucketIndex) const
{
    SDL_assert(bucketIndex < Scene::kClusterBucketCount);
    return m_ClusterCountersReadback[bucketIndex].m_bHasLatest;
}

void Renderer::RequestClusterCountersReadback(nvrhi::BufferHandle counters, nvrhi::CommandListHandle commandList,
                                             uint32_t bucketIndex, const char* bucketName, float focalPixels)
{
    SDL_assert(counters != nullptr);
    SDL_assert(bucketName != nullptr);
    SDL_assert(bucketIndex < Scene::kClusterBucketCount);

    ClusterCountersReadback& readback = m_ClusterCountersReadback[bucketIndex];

    if (!readback.m_Staging)
    {
        nvrhi::BufferDesc desc;
        desc.byteSize = sizeof(srrhi::ClusterCounters);
        desc.structStride = sizeof(srrhi::ClusterCounters);
        desc.cpuAccess = nvrhi::CpuAccessMode::Read;
        desc.debugName = bucketIndex == Scene::kClusterBucketOpaque ? "ClusterCountersStagingOpaque"
                       : bucketIndex == Scene::kClusterBucketMasked ? "ClusterCountersStagingMasked"
                       : "ClusterCountersStagingTransparent";
        readback.m_Staging = m_RHI->m_NvrhiDevice->createBuffer(desc);
    }

    commandList->copyBuffer(readback.m_Staging, 0, counters, 0, sizeof(srrhi::ClusterCounters));

    readback.m_BucketName = bucketName;
    readback.m_FocalPixels = focalPixels;
}

uint64_t Renderer::GetTileStreamingBudgetBytes() const
{
    const uint64_t budgetBytes = GetStreamingBudgetBytes();
    if (budgetBytes == 0)
        return 0;

    const uint64_t geometryBytes = m_GeometryStreaming ? m_GeometryStreaming->GetReservedBytes() : 0;
    return budgetBytes > geometryBytes ? budgetBytes - geometryBytes : 0;
}

void Renderer::LogClusterCounters()
{
    // One line per run for the geometry streaming state, with no GPU wait of its own: the counters are the host's.
    if (m_GeometryStreaming && Config::Get().m_ClusterStreamStatsFrame >= 0 &&
        m_FrameNumber == uint64_t(Config::Get().m_ClusterStreamStatsFrame))
    {
        const GeometryStreaming::Stats& stats = m_GeometryStreaming->GetStats();
        const double mb = 1.0 / (1024.0 * 1024.0);
        SDL_Log("[ClusterLod] streaming: %u/%u groups resident (%.2f / %.2f MB, %.2f MB not in a blob), %u active, "
            "loaded %u (%.2f MB), unloaded %u, dropped %u, %u requests last frame, blob file %.2f MB, budget %llu MB/frame",
            stats.m_ResidentGroups, stats.m_GroupCount, double(stats.m_ResidentBytes) * mb,
            double(stats.m_ArenaBytes) * mb, double(stats.m_WastedBytes) * mb, stats.m_ActiveGroups,
            stats.m_LoadedThisFrame, double(stats.m_LoadBytesThisFrame) * mb, stats.m_UnloadedThisFrame,
            stats.m_DroppedLoads, stats.m_RequestsLastFrame, double(stats.m_BlobFileBytes) * mb,
            static_cast<unsigned long long>(stats.m_LoadBudgetBytes / (1024ull * 1024ull)));
    }

    // A legacy-path stats run has no cluster counters to log, but its base pass statistics are the point of it.
    bool anyBucketNamed = false;
    for (uint32_t i = 0; i < Scene::kClusterBucketCount; ++i)
    {
        anyBucketNamed = anyBucketNamed || m_ClusterCountersReadback[i].m_BucketName != nullptr;
    }
    if (!anyBucketNamed && m_SelectedRendererIndexForPipelineStatistics == -1)
    {
        return;
    }

    // The copies went out with this frame's command lists, so the GPU has to be done before the staging buffers
    // are read.
    m_RHI->m_NvrhiDevice->waitForIdle();

    Vector3 viewPosition = m_Scene.m_Camera.GetPosition();
    if (Config::Get().m_ClusterFreezeCulling)
        viewPosition = m_Scene.m_FrozenCullingCameraPos;

    for (uint32_t bucketIndex = 0; bucketIndex < Scene::kClusterBucketCount; ++bucketIndex)
    {
        ClusterCountersReadback& readback = m_ClusterCountersReadback[bucketIndex];
        if (readback.m_BucketName == nullptr)
            continue;

        const void* data = m_RHI->m_NvrhiDevice->mapBuffer(readback.m_Staging, nvrhi::CpuAccessMode::Read);
        SDL_assert(data != nullptr);
        if (data == nullptr)
            continue;

        srrhi::ClusterCounters counters;
        memcpy(&counters, data, sizeof(counters));
        m_RHI->m_NvrhiDevice->unmapBuffer(readback.m_Staging);

        const Scene::BucketInfo& bucket = bucketIndex == Scene::kClusterBucketOpaque ? m_Scene.m_OpaqueBucket
                                      : bucketIndex == Scene::kClusterBucketMasked ? m_Scene.m_MaskedBucket
                                      : m_Scene.m_TransparentBucket;

        ClusterLod::CutParams params;
        params.m_ViewPosition = viewPosition;
        params.m_FocalPixels = readback.m_FocalPixels;
        params.m_PixelErrorThreshold = Config::Get().m_ClusterPixelError;
        params.m_ForcedLODLevel = Config::Get().m_ClusterForcedLOD;

        const uint32_t reference = CountReferenceCutClusters(m_Scene, bucket, params);
        const DiscreteLodReference discreteReference = CountReferenceDiscreteLod(m_Scene, bucket, params);

        // The second pass adds to what is drawn, not to what the first pass requested, so the cut comparison has
        // to see both lists.
        const uint32_t drawnClusters = counters.m_ClusterCount + counters.m_SecondPassClusterCount;

        SDL_Log("[ClusterLod] %s traversal: %u instances, %u nodes, %u groups, %u clusters (%u capped, %u above "
            "level 0, %u on the compute raster), %u revived | rejected %u nodes, %u groups and %u clusters | CPU cut "
            "reference: %u clusters (%s)",
            readback.m_BucketName, counters.m_InstanceCount, counters.m_NodeCount, counters.m_GroupCount,
            counters.m_ClusterCount, counters.m_ClusterCapped, counters.m_CoarseClusterCount,
            counters.m_ComputeClusterCount, counters.m_SecondPassClusterCount,
            counters.m_RejectNodeCount, counters.m_RejectGroupCount, counters.m_RejectClusterCount, reference,
            drawnClusters == reference ? "match" : "differs");

        // The discrete classification is per instance and camera dependent, so the only meaningful check is a
        // second, independent evaluation of it. Culling has to be off for the cluster counts to be comparable: the
        // GPU's number is what survived culling, the reference's is the whole level.
        SDL_Log("[ClusterLod] %s discrete LOD: %u instances, %u clusters | CPU reference: %u instances, %u clusters (%s%s)",
            readback.m_BucketName, counters.m_DiscreteInstanceCount, counters.m_DiscreteClusterCount,
            discreteReference.m_Instances, discreteReference.m_Clusters,
            counters.m_DiscreteInstanceCount == discreteReference.m_Instances ? "instances match" : "instances differ",
            Config::Get().m_ClusterDisableCulling ?
                (counters.m_DiscreteClusterCount == discreteReference.m_Clusters ? ", clusters match" : ", clusters differ") :
                ", cluster counts need --cluster-no-culling");

        readback.m_BucketName = nullptr;
    }

    // The opaque renderer's own query, i.e. the draw path under test: the cluster path reports mesh-shader
    // primitives, and the pixel-shader invocations say whether it shaded the same surface. One line per run, two
    // frames after the stats frame so the double-buffered query has resolved.
    if (m_SelectedRendererIndexForPipelineStatistics != -1 && Config::Get().m_ClusterStatsFrame >= 0 &&
        m_FrameNumber == uint64_t(Config::Get().m_ClusterStatsFrame) + 2)
    {
        const nvrhi::PipelineStatistics& stats = m_SelectedBasePassPipelineStatistics;
        SDL_Log("[ClusterLod] base pass: %llu IA primitives, %llu mesh-shader primitives, %llu mesh-shader threads, "
            "%llu pixel invocations, %llu vertex invocations, %llu compute invocations",
            static_cast<unsigned long long>(stats.IAPrimitives), static_cast<unsigned long long>(stats.MSPrimitives),
            static_cast<unsigned long long>(stats.MSInvocations), static_cast<unsigned long long>(stats.PSInvocations),
            static_cast<unsigned long long>(stats.VSInvocations), static_cast<unsigned long long>(stats.CSInvocations));

        m_SelectedRendererIndexForPipelineStatistics = -1;
    }
}
void Renderer::ExecutePendingCommandLists()
{
    PROFILE_FUNCTION();
    SINGLE_THREAD_GUARD();

    const bool bFramePipelining = Config::Get().m_EnableFramePipelining;

    // Without pipelining the GPU must be idle before this frame is submitted: the graph reuses the same
    // transient memory every frame and deferred releases are flushed by the next Compile().
    if (!bFramePipelining)
    {
        PROFILE_SCOPED("WaitForIdle");
        const uint64_t waitStartNs = SDL_GetTicksNS();
        m_RHI->m_NvrhiDevice->waitForIdle();
        m_ExecuteWaitTime = SDL_NS_TO_MS(static_cast<double>(SDL_GetTicksNS() - waitStartNs));

        // Every submission completed, so every published timer query is readable.
        const uint32_t frameIndex = m_GpuPassTimers.GetFrameIndex();
        m_GpuPassTimers.Resolve(m_RHI->m_NvrhiDevice, frameIndex > 0 ? frameIndex - 1 : 0, frameIndex > 0);
    }

    m_CommandListFreeList.insert(m_CommandListFreeList.end(), m_InFlightCommandLists.begin(), m_InFlightCommandLists.end());
    m_InFlightCommandLists.clear();

    bool bSubmitted = false;
    if (!m_PendingCommandLists.empty())
    {
        // Submit GPU profiling blocks in the same order as command list execution.
        // MICROPROFILE_GPU_SUBMIT must be called in submission order so microprofile
        // can correlate GPU timestamps across frames correctly.
        for (const nvrhi::CommandListHandle& handle : m_PendingCommandLists)
        {
            if (handle->m_GPULog != ULLONG_MAX)
            {
                MicroProfileGpuSubmit((uint32_t)nvrhi::CommandQueue::Graphics, handle->m_GPULog);
                handle->m_GPULog = ULLONG_MAX;
            }
        }

        if (Config::Get().ExecutePerPass || Config::Get().ExecutePerPassAndWait)
        {
            for (const nvrhi::CommandListHandle& handle : m_PendingCommandLists)
            {
                m_RHI->m_NvrhiDevice->executeCommandList(handle);

                if (Config::Get().ExecutePerPassAndWait)
                {
                    m_RHI->m_NvrhiDevice->waitForIdle();
                }
            }
        }
        else
        {
            std::vector<nvrhi::ICommandList*> rawLists;
            rawLists.reserve(m_PendingCommandLists.size());
            for (const nvrhi::CommandListHandle& handle : m_PendingCommandLists)
            {
                rawLists.push_back(handle.Get());
            }

            m_RHI->m_NvrhiDevice->executeCommandLists(rawLists.data(), rawLists.size());
        }

        m_InFlightCommandLists.insert(m_InFlightCommandLists.end(), m_PendingCommandLists.begin(), m_PendingCommandLists.end());
        m_PendingCommandLists.clear();
        bSubmitted = true;
    }

    // Record which submission owns the graph heap set (and back buffer) this frame used. The frame that
    // reuses that slot waits on this event in WaitForGraphMemoryFrame. Extra submissions with the same frame
    // number (the scene load submits several times before the loop starts) simply overwrite the event: the
    // newest fence value covers all of them.
    if (bFramePipelining && bSubmitted)
    {
        FrameSubmission& submission = m_FrameSubmissions[m_FrameNumber % kFramesInFlight];
        if (!submission.m_Event)
            submission.m_Event = m_RHI->m_NvrhiDevice->createEventQuery();
        if (submission.m_Event)
        {
            m_RHI->m_NvrhiDevice->setEventQuery(submission.m_Event.Get(), nvrhi::CommandQueue::Graphics);
            submission.m_Frame = m_FrameNumber;
            submission.m_bPending = true;
        }
    }

    // Arm the consumers' event queries: each is signalled once everything submitted above has executed.
    for (const nvrhi::EventQueryHandle& event : m_EventsToSignal)
    {
        m_RHI->m_NvrhiDevice->setEventQuery(event.Get(), nvrhi::CommandQueue::Graphics);
    }
    m_EventsToSignal.clear();
}

std::pair<uint32_t, uint32_t> Renderer::SwapchainSize()
{
    const auto& ext = m_RHI->m_SwapchainExtent;
    return { ext.x, ext.y };
}

MicroProfileThreadLogGpu*& Renderer::GetGPULogForCurrentThread()
{
    thread_local MicroProfileThreadLogGpu* tl_GPULog = nullptr;
    return tl_GPULog;
}

nvrhi::BindingSetDesc Renderer::CreateBindingSetDesc(std::span<const srrhi::ResourceEntry> resources, uint32_t pushConstantBytes)
{
    auto SRRHIDimensionToNVRHIDimension = [](srrhi::TextureDimension dim)
    {
        switch (dim)
        {
        case srrhi::TextureDimension::None:
            SDL_assert(false && "Unexpected TextureDimension::None for a texture resource");
            return nvrhi::TextureDimension::Unknown;

        case srrhi::TextureDimension::Texture1D: return nvrhi::TextureDimension::Texture1D;
        case srrhi::TextureDimension::Texture1DArray: return nvrhi::TextureDimension::Texture1DArray;
        case srrhi::TextureDimension::Texture2D: return nvrhi::TextureDimension::Texture2D;
        case srrhi::TextureDimension::Texture2DArray: return nvrhi::TextureDimension::Texture2DArray;
        case srrhi::TextureDimension::Texture2DMS: return nvrhi::TextureDimension::Texture2DMS;
        case srrhi::TextureDimension::Texture2DMSArray: return nvrhi::TextureDimension::Texture2DMSArray;
        case srrhi::TextureDimension::Texture3D: return nvrhi::TextureDimension::Texture3D;
        }

        SDL_assert(false && "Unknown texture dimension");
        return nvrhi::TextureDimension::Unknown;
    };

    nvrhi::BindingSetDesc desc;

    for (const srrhi::ResourceEntry& entry : resources)
    {
        if (entry.type != srrhi::ResourceType::PushConstants && !entry.pResource)
        {
            SDL_Log("Null resource entry found in CreateBindingSetDesc: %s", entry.resourceName);
            SDL_assert(false && "Null resource entry found in CreateBindingSetDesc");
        }

        // Build texture subresource set from the mip/slice fields.
        // -1 values map to AllMipLevels / AllArraySlices.
        const nvrhi::TextureSubresourceSet subresources{
            static_cast<nvrhi::MipLevel>(entry.baseMipLevel),
            entry.numMipLevels < 0
                ? nvrhi::TextureSubresourceSet::AllMipLevels
                : static_cast<nvrhi::MipLevel>(entry.numMipLevels),
            static_cast<nvrhi::ArraySlice>(entry.baseArraySlice),
            entry.numArraySlices < 0
                ? nvrhi::TextureSubresourceSet::AllArraySlices
                : static_cast<nvrhi::ArraySlice>(entry.numArraySlices)
        };

        switch (entry.type)
        {
        case srrhi::ResourceType::Texture_SRV:
            desc.addItem(nvrhi::BindingSetItem::Texture_SRV(
                entry.slot,
                static_cast<nvrhi::ITexture*>(entry.pResource),
                nvrhi::Format::UNKNOWN,
                subresources,
                SRRHIDimensionToNVRHIDimension(entry.textureDimension)
            ));
            break;

        case srrhi::ResourceType::Texture_UAV:
            // UAV subresource set: numMipLevels is always 1 per NVRHI convention,
            // already guaranteed by the srrhi setter (SetFoo(ptr, baseMip) hardcodes 1).
            desc.addItem(nvrhi::BindingSetItem::Texture_UAV(
                entry.slot, 
                static_cast<nvrhi::ITexture*>(entry.pResource),
                nvrhi::Format::UNKNOWN,
                subresources,
                SRRHIDimensionToNVRHIDimension(entry.textureDimension)
            ));
            break;

        case srrhi::ResourceType::TypedBuffer_SRV:
            desc.addItem(nvrhi::BindingSetItem::TypedBuffer_SRV(entry.slot, static_cast<nvrhi::IBuffer*>(entry.pResource)));
            break;

        case srrhi::ResourceType::TypedBuffer_UAV:
            desc.addItem(nvrhi::BindingSetItem::TypedBuffer_UAV(entry.slot, static_cast<nvrhi::IBuffer*>(entry.pResource)));
            break;

        case srrhi::ResourceType::StructuredBuffer_SRV:
            desc.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(entry.slot, static_cast<nvrhi::IBuffer*>(entry.pResource)));
            break;

        case srrhi::ResourceType::StructuredBuffer_UAV:
            desc.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(entry.slot, static_cast<nvrhi::IBuffer*>(entry.pResource)));
            break;

        case srrhi::ResourceType::RawBuffer_SRV:
            desc.addItem(nvrhi::BindingSetItem::RawBuffer_SRV(entry.slot, static_cast<nvrhi::IBuffer*>(entry.pResource)));
            break;

        case srrhi::ResourceType::RawBuffer_UAV:
            desc.addItem(nvrhi::BindingSetItem::RawBuffer_UAV(entry.slot, static_cast<nvrhi::IBuffer*>(entry.pResource)));
            break;

        case srrhi::ResourceType::ConstantBuffer:
            desc.addItem(nvrhi::BindingSetItem::ConstantBuffer(entry.slot, static_cast<nvrhi::IBuffer*>(entry.pResource)));
            break;

        case srrhi::ResourceType::Sampler:
            desc.addItem(nvrhi::BindingSetItem::Sampler(entry.slot, static_cast<nvrhi::ISampler*>(entry.pResource)));
            break;

        case srrhi::ResourceType::RayTracingAccelStruct:
            desc.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(entry.slot, static_cast<nvrhi::rt::IAccelStruct*>(entry.pResource)));
            break;

        case srrhi::ResourceType::PushConstants:
            SDL_assert(pushConstantBytes > 0);
            desc.addItem(nvrhi::BindingSetItem::PushConstants(entry.slot, pushConstantBytes));
            break;
        }
    }

    return desc;
}

std::string_view ScopedGpuProfile::BuildMicroProfileName(std::string_view name)
{
    constexpr size_t kMaxMicroProfileTimerNameLen = MICROPROFILE_NAME_MAX_LEN - 1;

    if (name.size() < kMaxMicroProfileTimerNameLen)
    {
        return name;
    }
    
    // Take the final MICROPROFILE_NAME_MAX_LEN - 1 characters
    return std::string_view{name.data() + (name.size() - kMaxMicroProfileTimerNameLen), kMaxMicroProfileTimerNameLen};
}

ScopedGpuProfile::ScopedGpuProfile(std::string_view name, const nvrhi::CommandListHandle& commandList)
    : m_Marker(commandList, name.data())
    , m_Token(MicroProfileGetToken("GPU", BuildMicroProfileName(name).data(), MP_AUTO, MicroProfileTokenTypeGpu, 0))
    , m_Scope(m_Token, Renderer::GetGPULogForCurrentThread())
    , m_CommandList(commandList.Get())
{
    m_TimerQuery = g_Renderer.m_GpuPassTimers.Begin(m_CommandList, name);
}

ScopedGpuProfile::~ScopedGpuProfile()
{
    if (m_TimerQuery)
    {
        g_Renderer.m_GpuPassTimers.End(m_CommandList, m_TimerQuery);
    }
}

thread_local bool tl_bScopedCommandListActive = false;

ScopedCommandList::ScopedCommandList(const nvrhi::CommandListHandle& commandList, std::string_view markerName)
    : m_CommandList(commandList)
    , m_MarkerName(markerName)
    , m_HasMarker(!m_MarkerName.empty())
{
    SDL_assert(!tl_bScopedCommandListActive && "Nested ScopedCommandList is not allowed");
    tl_bScopedCommandListActive = true;

    m_CommandList->open();

    if (m_HasMarker)
    {
        g_Renderer.m_RHI->SetCommandListDebugName(commandList, markerName);
    }

    if (m_HasMarker)
    {
        m_CommandList->beginMarker(m_MarkerName.c_str());
    }

    if (!Renderer::GetGPULogForCurrentThread())
    {
        Renderer::GetGPULogForCurrentThread() = MicroProfileThreadLogGpuAlloc();
    }
    MicroProfileGpuBegin(m_CommandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList).pointer, Renderer::GetGPULogForCurrentThread());
}

ScopedCommandList::~ScopedCommandList()
{
    SDL_assert(Renderer::GetGPULogForCurrentThread());
    m_CommandList->m_GPULog = MicroProfileGpuEnd(Renderer::GetGPULogForCurrentThread());

    if (m_HasMarker)
    {
        m_CommandList->endMarker();
    }
    m_CommandList->close();

    tl_bScopedCommandListActive = false;
}
