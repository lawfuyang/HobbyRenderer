cmake_minimum_required(VERSION 3.16)
project(HobbyRenderer)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Speed up MSVC builds by enabling multi-processor compilation.
if(MSVC)
    add_compile_options(/MP)
endif()

# ============================================================================
# Function to download and extract a library from GitHub
# ============================================================================
function(download_library LIB_NAME LIB_VERSION DOWNLOAD_URL LIB_PATTERN)
    set(LIB_INSTALL_DIR "${CMAKE_SOURCE_DIR}/external/${LIB_NAME}")
    set(LIB_VERSION_FILE "${LIB_INSTALL_DIR}/version.txt")

    # Ensure the library directory exists before any further operations
    if(NOT EXISTS "${LIB_INSTALL_DIR}")
        file(MAKE_DIRECTORY "${LIB_INSTALL_DIR}")
    endif()
    
    # Check if library needs to be downloaded
    set(NEEDS_DOWNLOAD TRUE)
    if(EXISTS "${LIB_VERSION_FILE}")
        file(READ "${LIB_VERSION_FILE}" INSTALLED_VERSION)
        string(STRIP "${INSTALLED_VERSION}" INSTALLED_VERSION)
        if("${INSTALLED_VERSION}" STREQUAL "${LIB_VERSION}")
            set(NEEDS_DOWNLOAD FALSE)
            message(STATUS "${LIB_NAME} ${INSTALLED_VERSION} already installed, skipping download")
        else()
            message(STATUS "${LIB_NAME} version mismatch (installed: ${INSTALLED_VERSION}, requested: ${LIB_VERSION}). Deleting old version and downloading new one...")
            # Delete the old library directory to clean up
            file(REMOVE_RECURSE "${LIB_INSTALL_DIR}")
            file(MAKE_DIRECTORY "${LIB_INSTALL_DIR}")
        endif()
    endif()
    
    if(NEEDS_DOWNLOAD)
        message(STATUS "Downloading ${LIB_NAME} ${LIB_VERSION}...")
        
        # Create external directory if it doesn't exist
        file(MAKE_DIRECTORY "${CMAKE_SOURCE_DIR}/external")
        
        set(LIB_ZIP "${CMAKE_SOURCE_DIR}/external/${LIB_NAME}-${LIB_VERSION}.zip")
        
        # Download library binaries
        file(DOWNLOAD "${DOWNLOAD_URL}" "${LIB_ZIP}" 
            SHOW_PROGRESS
            STATUS DOWNLOAD_STATUS)
        
        list(GET DOWNLOAD_STATUS 0 DOWNLOAD_RESULT)
        if(NOT DOWNLOAD_RESULT EQUAL 0)
            list(GET DOWNLOAD_STATUS 1 ERROR_MESSAGE)
            message(FATAL_ERROR "Failed to download ${LIB_NAME}: ${ERROR_MESSAGE}")
        endif()
        
        # Extract the zip file
        message(STATUS "Extracting ${LIB_NAME}...")
        execute_process(
            COMMAND ${CMAKE_COMMAND} -E tar xf "${LIB_ZIP}" --format=zip
            WORKING_DIRECTORY "${LIB_INSTALL_DIR}/"
            RESULT_VARIABLE EXTRACT_RESULT
        )
        
        if(NOT EXTRACT_RESULT EQUAL 0)
            message(FATAL_ERROR "Failed to extract ${LIB_NAME} zip file")
        endif()

        # Extraction restores the timestamps stored in the archive, which are older than the objects built
        # from the previous version. MSBuild's dependency tracking is mtime based, so it would consider
        # those objects up to date and keep compiling against the old headers (e.g. an updated Agility SDK
        # still exporting the previous D3D12_SDK_VERSION). file(TOUCH) takes one path per argument, so the
        # list is walked rather than passed as a single quoted string.
        file(GLOB_RECURSE LIB_EXTRACTED FILES LIST_DIRECTORIES false "${LIB_INSTALL_DIR}/*")
        foreach(LIB_EXTRACTED_FILE IN LISTS LIB_EXTRACTED)
            file(TOUCH "${LIB_EXTRACTED_FILE}")
        endforeach()

        # Delete the zip file
        file(REMOVE "${LIB_ZIP}")
        
        # Create version file to track installed version
        file(WRITE "${LIB_VERSION_FILE}" "${LIB_VERSION}")
        message(STATUS "${LIB_NAME} ${LIB_VERSION} installed successfully")
    endif()
endfunction()

# ============================================================================
# stage_dll — stage a runtime DLL next to the executable (bin/).
#
# A symlink avoids duplicating the file, but creating one on Windows needs
# Developer Mode or elevation — and when it fails, CREATE_LINK leaves behind a
# ZERO-BYTE file that makes the game abort at DLL-load time with
# STATUS_STACK_BUFFER_OVERRUN and no diagnostics. So: check the result, and
# fall back to a real copy. Shared by SDL3.dll and the DXC runtime DLLs.
# ============================================================================
function(stage_dll SRC DST)
    if(NOT EXISTS "${SRC}")
        message(WARNING "stage_dll: source missing: ${SRC}")
        return()
    endif()

    # A staged copy has to match the library it was downloaded from: comparing content instead of mere
    # existence makes bumping a dependency replace the file instead of silently keeping the old build.
    if(EXISTS "${DST}")
        file(SHA256 "${SRC}" SRC_HASH)
        file(SHA256 "${DST}" DST_HASH)
        if(SRC_HASH STREQUAL DST_HASH)
            return()
        endif()

        message(STATUS "stage_dll: ${DST} does not match its source, restaging")
        file(REMOVE "${DST}")
    endif()

    file(CREATE_LINK "${SRC}" "${DST}" SYMBOLIC RESULT LINK_RESULT)
    set(LINK_OK FALSE)
    if(LINK_RESULT EQUAL 0 AND EXISTS "${DST}")
        file(SIZE "${DST}" DST_SIZE)
        if(DST_SIZE GREATER 0)
            set(LINK_OK TRUE)
        endif()
    endif()

    if(NOT LINK_OK)
        message(STATUS "${DST} symlink unavailable, copying instead")
        file(REMOVE "${DST}")
        get_filename_component(DST_DIR "${DST}" DIRECTORY)
        file(COPY "${SRC}" DESTINATION "${DST_DIR}")
    endif()
endfunction()

# ============================================================================
# Download Libraries
# ============================================================================

# ---------------------------------------------------------------------------
# SDL3
# ---------------------------------------------------------------------------
set(SDL3_VERSION "3.4.22")
set(SDL3_URL "https://github.com/libsdl-org/SDL/releases/download/release-${SDL3_VERSION}/SDL3-devel-${SDL3_VERSION}-VC.zip")
download_library("SDL3" "${SDL3_VERSION}" "${SDL3_URL}" "SDL3-*")
set(SDL3_INSTALL_DIR "${CMAKE_SOURCE_DIR}/external/SDL3")
if(WIN32)
    stage_dll("${SDL3_INSTALL_DIR}/SDL3-${SDL3_VERSION}/lib/x64/SDL3.dll" "${CMAKE_SOURCE_DIR}/bin/SDL3.dll")
endif()

# ---------------------------------------------------------------------------
# Agility SDK
# ---------------------------------------------------------------------------
set(AGILITY_SDK_VERSION "1.621.0")
set(AGILITY_SDK_URL "https://www.nuget.org/api/v2/package/Microsoft.Direct3D.D3D12/${AGILITY_SDK_VERSION}")
download_library("AgilitySDK" "${AGILITY_SDK_VERSION}" "${AGILITY_SDK_URL}" "AgilitySDK-*")
set(AGILITY_SDK_INSTALL_DIR "${CMAKE_SOURCE_DIR}/external/AgilitySDK")
if(WIN32)
    stage_dll("${AGILITY_SDK_INSTALL_DIR}/build/native/bin/x64/D3D12Core.dll" "${CMAKE_SOURCE_DIR}/bin/D3D12Core.dll")
    stage_dll("${AGILITY_SDK_INSTALL_DIR}/build/native/bin/x64/d3d12SDKLayers.dll" "${CMAKE_SOURCE_DIR}/bin/d3d12SDKLayers.dll")
endif()

# ---------------------------------------------------------------------------
# cgltf (glTF loader) - downloaded into external/cgltf and compiled
# ---------------------------------------------------------------------------
set(CGLTF_VERSION "1.15")
set(CGLTF_URL "https://github.com/jkuhlmann/cgltf/archive/refs/tags/v${CGLTF_VERSION}.zip")
download_library("cgltf" "v${CGLTF_VERSION}" "${CGLTF_URL}" "cgltf-*")
set(CGLTF_INSTALL_DIR "${CMAKE_SOURCE_DIR}/external/cgltf")
set(CGLTF_SUBDIR "cgltf-${CGLTF_VERSION}")
set(CGLTF_SRC_DIR "${CGLTF_INSTALL_DIR}/${CGLTF_SUBDIR}")

# ---------------------------------------------------------------------------
# CORTAO (circular occluder ambient occlusion)
# Reference shader headers and the pre-generated occluder lookup tables. The repository publishes no
# release archives, so the commit this integration was tested against is pinned; GitHub names the
# extracted folder CORTAO-<commit>.
# ---------------------------------------------------------------------------
set(CORTAO_VERSION "420b168d88dd6f9276077ba62f3711cac9d7b46c")
set(CORTAO_URL "https://github.com/theagentd/CORTAO/archive/${CORTAO_VERSION}.zip")
download_library("CORTAO" "${CORTAO_VERSION}" "${CORTAO_URL}" "CORTAO-*")
set(CORTAO_SRC_DIR "${CMAKE_SOURCE_DIR}/external/CORTAO/CORTAO-${CORTAO_VERSION}")

# ----------------------------------------------------------------------------
# DirectX Shader Compiler (DXC) - downloaded into external/dxc
# ----------------------------------------------------------------------------
set(DXC_VERSION "v1.10.2611")
set(DXC_URL "https://github.com/microsoft/DirectXShaderCompiler/releases/download/${DXC_VERSION}/dxc_2026_11_26.zip")
download_library("dxc" "${DXC_VERSION}" "${DXC_URL}" "dxc_*")
set(DXC_INSTALL_DIR "${CMAKE_SOURCE_DIR}/external/dxc")
set(DXC_EXE "${DXC_INSTALL_DIR}/bin/x64/dxc.exe")

# ---------------------------------------------------------------------------
# MathLib (ML)
# ---------------------------------------------------------------------------
set(ML_VERSION "11")
set(ML_URL "https://github.com/NVIDIA-RTX/MathLib/archive/refs/tags/v${ML_VERSION}.zip")
download_library("MathLib" "${ML_VERSION}" "${ML_URL}" "MathLib-*")
set(ML_INSTALL_DIR "${CMAKE_SOURCE_DIR}/external/MathLib")
set(ML_SUBDIR "MathLib-${ML_VERSION}")
set(ML_SRC_DIR "${ML_INSTALL_DIR}/${ML_SUBDIR}")

# ---------------------------------------------------------------------------
# Microsoft DirectStorage
# ---------------------------------------------------------------------------
set(DIRECTSTORAGE_VERSION "1.4.0" CACHE STRING
    "Microsoft.Direct3D.DirectStorage NuGet version")
set(DIRECTSTORAGE_URL
    "https://www.nuget.org/api/v2/package/Microsoft.Direct3D.DirectStorage/${DIRECTSTORAGE_VERSION}")
download_library("DirectStorage" "${DIRECTSTORAGE_VERSION}" "${DIRECTSTORAGE_URL}" "DirectStorage-*")
set(DIRECTSTORAGE_INSTALL_DIR "${CMAKE_SOURCE_DIR}/external/DirectStorage")
if(WIN32)
    stage_dll("${DIRECTSTORAGE_INSTALL_DIR}/native/bin/x64/dstorage.dll"
              "${CMAKE_SOURCE_DIR}/bin/dstorage.dll")
    stage_dll("${DIRECTSTORAGE_INSTALL_DIR}/native/bin/x64/dstoragecore.dll"
              "${CMAKE_SOURCE_DIR}/bin/dstoragecore.dll")
endif()

# ----------------------------------------------------------------------------
# NVIDIA REAL-TIME DENOISERS (NRD)
# ----------------------------------------------------------------------------
set(NRD_VERSION "4.18.0")
set(NRD_URL "https://github.com/NVIDIA-RTX/NRD/archive/refs/tags/v${NRD_VERSION}.zip")
download_library("NRD" "${NRD_VERSION}" "${NRD_URL}" "NRD-*")
set(NRD_INSTALL_DIR "${CMAKE_SOURCE_DIR}/external/NRD")
set(NRD_SUBDIR "NRD-${NRD_VERSION}")
set(NRD_SRC_DIR "${NRD_INSTALL_DIR}/${NRD_SUBDIR}")
if(WIN32)
    file(CREATE_LINK "${NRD_SRC_DIR}/Shaders/Shaders.cfg" "${CMAKE_SOURCE_DIR}/src/Shaders/NRDShaders.cfg" SYMBOLIC)
    file(CREATE_LINK "${NRD_SRC_DIR}/Shaders/NRD.hlsli" "${CMAKE_SOURCE_DIR}/src/Shaders/NRD.hlsli" SYMBOLIC)
    file(CREATE_LINK "${NRD_SRC_DIR}/Shaders/NRDConfig.hlsli" "${CMAKE_SOURCE_DIR}/src/Shaders/NRDConfig.hlsli" SYMBOLIC)
endif()

# ----------------------------------------------------------------------------
# AMD FSR SDK
# ----------------------------------------------------------------------------
SET(FSR_SDK_VERSION "2.4.0")
SET(FSR_SDK_URL "https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/archive/refs/tags/v${FSR_SDK_VERSION}.zip")
download_library("FSR_SDK" "${FSR_SDK_VERSION}" "${FSR_SDK_URL}" "FidelityFX-SDK-*")
set(FSR_SDK_INSTALL_DIR "${CMAKE_SOURCE_DIR}/external/FSR_SDK")
set(FSR_SDK_SUBDIR "FidelityFX-SDK-${FSR_SDK_VERSION}")
set(FSR_SDK_SRC_DIR "${FSR_SDK_INSTALL_DIR}/${FSR_SDK_SUBDIR}")
SET(FSR_SDK_FIDELITY_FX_DIR "${FSR_SDK_SRC_DIR}/Kits/FidelityFX")
SET(FSR_SDK_BIN_DIR "${FSR_SDK_FIDELITY_FX_DIR}/signedbin")
if(WIN32)
    file(GLOB FSR_DLL_FILES "${FSR_SDK_BIN_DIR}/*.dll")
    foreach(FSR_DLL ${FSR_DLL_FILES})
        get_filename_component(FSR_DLL_FILENAME ${FSR_DLL} NAME)
        stage_dll("${FSR_DLL}" "${CMAKE_SOURCE_DIR}/bin/${FSR_DLL_FILENAME}")
    endforeach()

    file(CREATE_LINK "${FSR_SDK_FIDELITY_FX_DIR}" "${CMAKE_SOURCE_DIR}/src/FidelityFX" SYMBOLIC)
endif()

# ----------------------------------------------------------------------------
# RTXTS-TTM (RTX Texture Streaming - Tiled Texture Manager Library)
# ----------------------------------------------------------------------------
set(RTXTSTTM_VERSION "0.7.1-release")
set(RTXTSTTM_URL "https://github.com/NVIDIA-RTX/RTXTS-TTM/archive/refs/tags/v${RTXTSTTM_VERSION}.zip")
download_library("RTXTS-TTM" "${RTXTSTTM_VERSION}" "${RTXTSTTM_URL}" "RTXTS-TTM-*")
set(RTXTSTTM_INSTALL_DIR "${CMAKE_SOURCE_DIR}/external/RTXTS-TTM")
set(RTXTSTTM_SUBDIR "RTXTS-TTM-${RTXTSTTM_VERSION}")
set(RTXTSTTM_SRC_DIR "${RTXTSTTM_INSTALL_DIR}/${RTXTSTTM_SUBDIR}")
set(RTXTSTTM_INCLUDE_DIR "${RTXTSTTM_SRC_DIR}/include")

set(NVRHI_WITH_VULKAN OFF CACHE BOOL "" FORCE)
set(NVRHI_WITH_DX11 OFF CACHE BOOL "" FORCE)
set(NVRHI_WITH_DX12 ON CACHE BOOL "" FORCE)
set(NVRHI_D3D12_WITH_DXR12_OPACITY_MICROMAP ON CACHE BOOL "" FORCE)

set(SRRHI_BUILD_VALIDATION_TARGETS OFF)
add_subdirectory(external/srrhi)
file(CREATE_LINK "${CMAKE_SOURCE_DIR}/external/srrhi/srrhi.h" "${CMAKE_SOURCE_DIR}/src/srrhi.h" SYMBOLIC)

set(SHADERMAKE_FIND_FXC OFF)
set(SHADERMAKE_FIND_DXC OFF)
add_subdirectory(external/ShaderMake)

add_subdirectory(${ML_SRC_DIR})

set(NRD_STATIC_LIBRARY ON)
set(NRD_DISABLE_SHADER_COMPILATION ON)
set(NRD_EMBEDS_SPIRV_SHADERS OFF)
set(NRD_EMBEDS_DXIL_SHADERS OFF)
set(NRD_EMBEDS_DXBC_SHADERS OFF)
add_subdirectory(${NRD_SRC_DIR})
if(MSVC)
    # MathLib's DoubleToGequal / DoubleToLequal discard frexp()'s result, while NRD builds with /W4 /WX.
    target_compile_options(NRD PRIVATE /wd4834)
endif()

add_subdirectory(external/nvrhi)
add_subdirectory(external/meshoptimizer)
add_subdirectory(external/microprofile)
add_subdirectory(external/rtxdi)
add_subdirectory(${RTXTSTTM_SRC_DIR})

# ============================================================================
# ImGui Configuration
# ============================================================================
set(IMGUI_SOURCE_DIR "${CMAKE_SOURCE_DIR}/external/imgui")
set(IMGUI_SOURCES
    ${IMGUI_SOURCE_DIR}/imgui.cpp
    ${IMGUI_SOURCE_DIR}/imgui_demo.cpp
    ${IMGUI_SOURCE_DIR}/imgui_draw.cpp
    ${IMGUI_SOURCE_DIR}/imgui_tables.cpp
    ${IMGUI_SOURCE_DIR}/imgui_widgets.cpp
    ${IMGUI_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
)

# Output all executables to /bin/ directory
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_SOURCE_DIR}/bin)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_SOURCE_DIR}/bin)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_SOURCE_DIR}/bin)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL ${CMAKE_SOURCE_DIR}/bin)

# ----------------------------------------------------------------------------
# RenderDoc in-application API header (src/RenderDocCapture.cpp)
#
# The header ships with RenderDoc and is taken from the installation rather than vendored, so the API table
# the renderer casts to is always the one the loaded library was built from. The search mirrors
# RenderDocCapture::Load: the executable directory first, then %ProgramFiles%/RenderDoc, with
# -DRENDERDOC_DIR=<dir> overriding both. The hit is linked into external/renderdoc/ (copied when a symlink is
# not permitted) and that directory is untracked, since it describes one machine's installation.
#
# A machine without RenderDoc is a supported configuration: the header is then absent, HOBBY_RENDERER_WITH_RENDERDOC
# stays undefined, and src/RenderDocCapture.cpp compiles to no-ops so the panel control stays greyed out.
# ----------------------------------------------------------------------------
set(RENDERDOC_DIR "" CACHE PATH "Directory holding renderdoc_app.h and renderdoc.dll")

set(RENDERDOC_HEADER_CANDIDATES "")
if(RENDERDOC_DIR)
    list(APPEND RENDERDOC_HEADER_CANDIDATES "${RENDERDOC_DIR}/renderdoc_app.h")
endif()
list(APPEND RENDERDOC_HEADER_CANDIDATES
    "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/renderdoc_app.h"
    "$ENV{ProgramFiles}/RenderDoc/renderdoc_app.h")

foreach(candidate IN LISTS RENDERDOC_HEADER_CANDIDATES)
    if(EXISTS "${candidate}")
        set(RENDERDOC_APP_HEADER "${candidate}")
        break()
    endif()
endforeach()

if(RENDERDOC_APP_HEADER)
    set(HOBBY_RENDERER_WITH_RENDERDOC ON)
    set(RENDERDOC_IMPORT_DIR "${CMAKE_SOURCE_DIR}/external/renderdoc")
    file(MAKE_DIRECTORY "${RENDERDOC_IMPORT_DIR}")
    file(CREATE_LINK "${RENDERDOC_APP_HEADER}" "${RENDERDOC_IMPORT_DIR}/renderdoc_app.h" SYMBOLIC RESULT _renderdocLinkResult)
    if(NOT _renderdocLinkResult STREQUAL "0")
        file(COPY_FILE "${RENDERDOC_APP_HEADER}" "${RENDERDOC_IMPORT_DIR}/renderdoc_app.h" ONLY_IF_DIFFERENT)
    endif()
    message(STATUS "RenderDoc API header: ${RENDERDOC_APP_HEADER}")
else()
    set(HOBBY_RENDERER_WITH_RENDERDOC OFF)
    message(STATUS "renderdoc_app.h not found (searched: ${RENDERDOC_HEADER_CANDIDATES}); "
                   "RenderDoc capture support is disabled")
endif()

# ----------------------------------------------------------------------------
# PIX (WinPixEventRuntime markers + programmatic GPU captures)
#
# Two halves, found separately:
#
#  - WinPixEventRuntime, whose pix3.h carries PIXBeginEvent/PIXEndEvent and the programmatic capture pair
#    PIXBeginCapture2/PIXEndCapture. Its newest version is read from nuget.org's flat-container index at
#    configure time and unpacked into external/WinPixEventRuntime (untracked, like the other downloads). When
#    the index cannot be reached the version pinned below is used, so an offline configure still builds.
#  - the PIX installation, which carries WinPixGpuCapturer.dll - the module PIXBeginCapture2 hands the
#    capture to, and it has to sit next to the executable - and pixtool.exe, which reads captures back. The
#    newest "Microsoft PIX/<version>" directory wins unless -DPIX_DIR points elsewhere.
#
# Either half missing keeps the build working: HOBBY_RENDERER_WITH_PIX stays undefined, src/PixCapture.cpp
# compiles to no-ops, and nvrhi keeps emitting markers through the Windows SDK's pix.h.
# ----------------------------------------------------------------------------
set(PIX_DIR "" CACHE PATH "PIX installation directory (holds pixtool.exe and WinPixGpuCapturer.dll)")
set(WINPIX_EVENT_RUNTIME_VERSION "" CACHE STRING "WinPixEventRuntime version; empty = newest on nuget.org")

set(_winpixFallbackVersion "1.0.240308001")
set(_winpixVersion "${WINPIX_EVENT_RUNTIME_VERSION}")
if(NOT _winpixVersion)
    set(_winpixIndexFile "${CMAKE_BINARY_DIR}/winpixeventruntime-versions.json")
    file(DOWNLOAD "https://api.nuget.org/v3-flatcontainer/winpixeventruntime/index.json" "${_winpixIndexFile}"
        STATUS _winpixIndexStatus TIMEOUT 20)
    list(GET _winpixIndexStatus 0 _winpixIndexResult)
    if(_winpixIndexResult EQUAL 0)
        file(READ "${_winpixIndexFile}" _winpixIndex)
        string(REGEX MATCHALL "[0-9]+\\.[0-9]+\\.[0-9]+" _winpixVersions "${_winpixIndex}")
        list(LENGTH _winpixVersions _winpixVersionCount)
        math(EXPR _winpixVersionLast "${_winpixVersionCount} - 1")
        list(GET _winpixVersions ${_winpixVersionLast} _winpixVersion)
        message(STATUS "WinPixEventRuntime: newest published version is ${_winpixVersion}")
    else()
        set(_winpixVersion "${_winpixFallbackVersion}")
        message(STATUS "WinPixEventRuntime: nuget.org index unavailable, falling back to ${_winpixVersion}")
    endif()
endif()

set(WINPIX_EVENT_RUNTIME_DIR "${CMAKE_SOURCE_DIR}/external/WinPixEventRuntime")
download_library("WinPixEventRuntime" "${_winpixVersion}"
    "https://api.nuget.org/v3-flatcontainer/winpixeventruntime/${_winpixVersion}/winpixeventruntime.${_winpixVersion}.nupkg"
    "WinPixEventRuntime-*")
set(WINPIX_EVENT_RUNTIME_INCLUDE_DIR "${WINPIX_EVENT_RUNTIME_DIR}/Include/WinPixEventRuntime")
set(WINPIX_EVENT_RUNTIME_X64_DIR "${WINPIX_EVENT_RUNTIME_DIR}/bin/x64")

if(EXISTS "${WINPIX_EVENT_RUNTIME_INCLUDE_DIR}/pix3.h" AND EXISTS "${WINPIX_EVENT_RUNTIME_X64_DIR}/WinPixEventRuntime.lib")
    set(HOBBY_RENDERER_WITH_PIX ON)
    message(STATUS "WinPixEventRuntime ${_winpixVersion}: ${WINPIX_EVENT_RUNTIME_DIR}")
    stage_dll("${WINPIX_EVENT_RUNTIME_X64_DIR}/WinPixEventRuntime.dll" "${CMAKE_SOURCE_DIR}/bin/WinPixEventRuntime.dll")
else()
    set(HOBBY_RENDERER_WITH_PIX OFF)
    message(WARNING "WinPixEventRuntime headers or libs missing in ${WINPIX_EVENT_RUNTIME_DIR}; "
                    "PIX capture support is disabled")
endif()

if(NOT PIX_DIR)
    file(GLOB _pixInstallCandidates LIST_DIRECTORIES true "$ENV{ProgramFiles}/Microsoft PIX/*")
    foreach(_pixCandidate IN LISTS _pixInstallCandidates)
        if(EXISTS "${_pixCandidate}/pixtool.exe")
            list(APPEND _pixInstallHits "${_pixCandidate}")
        endif()
    endforeach()
    if(_pixInstallHits)
        list(SORT _pixInstallHits)
        list(LENGTH _pixInstallHits _pixHitCount)
        math(EXPR _pixHitLast "${_pixHitCount} - 1")
        list(GET _pixInstallHits ${_pixHitLast} PIX_DIR)
    endif()
endif()

if(PIX_DIR AND EXISTS "${PIX_DIR}/WinPixGpuCapturer.dll")
    # PIXBeginCapture2 loads the capturer by name, so a copy has to sit next to the executable.
    stage_dll("${PIX_DIR}/WinPixGpuCapturer.dll" "${CMAKE_SOURCE_DIR}/bin/WinPixGpuCapturer.dll")
    message(STATUS "PIX installation: ${PIX_DIR}")
elseif(PIX_DIR)
    message(STATUS "PIX installation at ${PIX_DIR} has no WinPixGpuCapturer.dll; programmatic captures will fail")
else()
    message(STATUS "Microsoft PIX not found (searched: $ENV{ProgramFiles}/Microsoft PIX/*); "
                   "programmatic captures stay unavailable")
endif()

# Find all C++ source files in src directory
file(GLOB_RECURSE SOURCES 
    "src/*.cpp"
    "src/*.h"
    "src/*.hpp"
)

# Everything is compiled straight into the executable: every renderer registers itself with a static initializer
# (REGISTER_RENDERER), and those objects would be dropped if they sat in a static library that nothing references.
set(APP_MAIN "${CMAKE_SOURCE_DIR}/src/AppMain.cpp")
list(REMOVE_ITEM SOURCES "${APP_MAIN}")

add_executable(${PROJECT_NAME} WIN32 ${APP_MAIN} ${SOURCES} ${IMGUI_SOURCES})

# CORTAO's pre-generated occluder lookup table. The renderer opens it next to the executable
# (SDL_GetBasePath()/cortao/...), so it is staged rather than compiled in.
add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_SOURCE_DIR}/bin/cortao"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CORTAO_SRC_DIR}/tables/occluder/24x24x16x16_R16_UINT.bin"
            "${CMAKE_SOURCE_DIR}/bin/cortao/24x24x16x16_R16_UINT.bin"
    COMMENT "Staging CORTAO occluder lookup table")

# Define Windows-specific macros to prevent min/max macro conflicts
if(MSVC)
    target_compile_definitions(${PROJECT_NAME} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# SDL_MAIN_HANDLED on every translation unit: SDL otherwise renames main() and defines the Windows entry point
# in the headers, which collides with the one src/AppMain.cpp provides itself.
target_compile_definitions(${PROJECT_NAME} PUBLIC SDL_MAIN_HANDLED)

# Precompiled header to speed up builds.
target_precompile_headers(${PROJECT_NAME} PRIVATE src/pch.h)

# Include directories
target_include_directories(${PROJECT_NAME} PRIVATE src)
target_include_directories(${PROJECT_NAME} PRIVATE src/shaders)
target_include_directories(${PROJECT_NAME} PRIVATE src/shaders/rtxdi/SharedShaderInclude/SharedShaderInclude)
# taskflow (external/taskflow) is the task pool every parallel loop runs on. Header-only: the include path is all
# it needs.
target_include_directories(${PROJECT_NAME} PRIVATE "${CMAKE_SOURCE_DIR}/external/taskflow")
# The Agility headers, so D3D12RHI.cpp exports the SDK version of the D3D12Core.dll staged above rather than
# the Windows SDK's older one.
target_include_directories(${PROJECT_NAME} PRIVATE "${AGILITY_SDK_INSTALL_DIR}/build/native/include")

# RenderDoc's in-application API header, imported above
if(HOBBY_RENDERER_WITH_RENDERDOC)
    target_include_directories(${PROJECT_NAME} PRIVATE ${RENDERDOC_IMPORT_DIR})
    target_compile_definitions(${PROJECT_NAME} PRIVATE HOBBY_RENDERER_WITH_RENDERDOC)
endif()

# WinPixEventRuntime: the marker/capture entry points behind HOBBY_RENDERER_WITH_PIX. USE_PIX is what turns
# pix3.h's inline no-ops into calls into the runtime, so it is defined for release builds too.
if(HOBBY_RENDERER_WITH_PIX)
    target_include_directories(${PROJECT_NAME} PRIVATE "${WINPIX_EVENT_RUNTIME_INCLUDE_DIR}")
    target_link_directories(${PROJECT_NAME} PRIVATE "${WINPIX_EVENT_RUNTIME_X64_DIR}")
    target_link_libraries(${PROJECT_NAME} PRIVATE WinPixEventRuntime)
    target_compile_definitions(${PROJECT_NAME} PRIVATE HOBBY_RENDERER_WITH_PIX USE_PIX)

    # nvrhi's beginMarker/endMarker belong to the same runtime, so the events PIX shows are exactly the
    # scopes this project opens. Without the runtime nvrhi keeps the SDK's legacy pix.h path.
    if(TARGET nvrhi_d3d12)
        target_include_directories(nvrhi_d3d12 PRIVATE "${WINPIX_EVENT_RUNTIME_INCLUDE_DIR}")
        target_compile_definitions(nvrhi_d3d12 PRIVATE USE_PIX NVRHI_WITH_WINPIX_EVENT_RUNTIME)
    endif()
endif()

# ImGui Include
target_include_directories(${PROJECT_NAME} PRIVATE ${IMGUI_SOURCE_DIR})
target_include_directories(${PROJECT_NAME} PRIVATE ${IMGUI_SOURCE_DIR}/backends)

# SDL3 Include and Link
target_include_directories(${PROJECT_NAME} PRIVATE "${SDL3_INSTALL_DIR}/SDL3-${SDL3_VERSION}/include")
target_link_directories(${PROJECT_NAME} PRIVATE "${SDL3_INSTALL_DIR}/SDL3-${SDL3_VERSION}/lib/x64")
target_link_libraries(${PROJECT_NAME} PRIVATE SDL3)

target_link_libraries(${PROJECT_NAME} PRIVATE dxgi)

target_include_directories(${PROJECT_NAME} PRIVATE "${CMAKE_SOURCE_DIR}/ShaderMake/ShaderMake")
target_link_libraries(${PROJECT_NAME} PRIVATE ShaderMakeBlob)

# Link NVRHI
target_link_libraries(${PROJECT_NAME} PRIVATE nvrhi)
target_link_libraries(${PROJECT_NAME} PRIVATE nvrhi_d3d12)

# Link meshoptimizer
target_link_libraries(${PROJECT_NAME} PRIVATE meshoptimizer)

# Link Microprofile
target_link_libraries(${PROJECT_NAME} PRIVATE microprofile)
target_compile_definitions(microprofile PUBLIC MICROPROFILE_USE_CONFIG=0 MICROPROFILE_GPU_TIMERS_D3D12=1)

# Link RTXDI
target_link_libraries(${PROJECT_NAME} PRIVATE Rtxdi)
target_include_directories(${PROJECT_NAME} PRIVATE "${CMAKE_SOURCE_DIR}/external/rtxdi/Include")

# cgltf Include
target_include_directories(${PROJECT_NAME} PRIVATE "${CGLTF_SRC_DIR}")

# meshoptimizer Include
target_include_directories(${PROJECT_NAME} PRIVATE "${CMAKE_SOURCE_DIR}/external/meshoptimizer/src")

# NRD
target_link_libraries(${PROJECT_NAME} PRIVATE NRD)
target_include_directories(${PROJECT_NAME} PRIVATE "${NRD_SRC_DIR}/Include")

# DirectStorage
target_include_directories(${PROJECT_NAME} PRIVATE "${DIRECTSTORAGE_INSTALL_DIR}/native/include")
target_link_directories(${PROJECT_NAME} PRIVATE "${DIRECTSTORAGE_INSTALL_DIR}/native/lib/x64")
target_link_libraries(${PROJECT_NAME} PRIVATE dstorage)

# SHARC
target_include_directories(${PROJECT_NAME} PRIVATE "${CMAKE_SOURCE_DIR}/external/SHARC/include")

# FidelityFX
target_link_libraries(${PROJECT_NAME} PRIVATE "${FSR_SDK_BIN_DIR}/amd_fidelityfx_loader_dx12.lib")

# TTM
target_include_directories(${PROJECT_NAME} PRIVATE "${RTXTSTTM_INCLUDE_DIR}")
target_link_libraries(${PROJECT_NAME} PRIVATE rtxts-ttm)

# ============================================================================
# PixProbe - reads captures through the PIX API (tools/PixProbe/main.cpp)
#
# The PIX API is loaded at run time (the tool resolves the installation itself and calls PixCreateFactory
# from pixapi.dll), so only the headers are needed here. See docs/pix-capture-debugging.md.
# ============================================================================
if(PIX_DIR AND EXISTS "${PIX_DIR}/include/PixApi.h")
    add_executable(PixProbe tools/PixProbe/main.cpp)
    target_include_directories(PixProbe PRIVATE "${PIX_DIR}/include")
    # The PIX headers name D3D12 types the Windows SDK does not ship yet.
    target_include_directories(PixProbe PRIVATE "${AGILITY_SDK_INSTALL_DIR}/build/native/include")
    target_compile_definitions(PixProbe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    set_target_properties(PixProbe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/bin")
    message(STATUS "PixProbe: enabled (headers from ${PIX_DIR}/include)")
else()
    message(STATUS "PixProbe: disabled (no PixApi.h under the found PIX installation)")
endif()

# ============================================================================
# ClusterLodTests - the offline cluster LOD builder's phase 0 gates
# (tests/ClusterLodTests.cpp, docs/cluster-lod-implementation-plan.md V0.1-V0.5)
#
# Only the builder and the CPU reference cut are compiled, so this runs without a device or a scene.
# ============================================================================
enable_testing()

add_executable(ClusterLodTests
    tests/ClusterLodTests.cpp
    src/ClusterLod.cpp
    src/ClusterLodBuilder.cpp
    src/Utilities.cpp)
target_precompile_headers(ClusterLodTests PRIVATE src/pch.h)
target_compile_definitions(ClusterLodTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN MICROPROFILE_USE_CONFIG=0)
target_include_directories(ClusterLodTests PRIVATE src)
target_include_directories(ClusterLodTests PRIVATE "${CMAKE_SOURCE_DIR}/external/nvrhi/include")
target_include_directories(ClusterLodTests PRIVATE "${CMAKE_SOURCE_DIR}/external/meshoptimizer/src")
target_include_directories(ClusterLodTests PRIVATE "${SDL3_INSTALL_DIR}/SDL3-${SDL3_VERSION}/include")
target_link_directories(ClusterLodTests PRIVATE "${SDL3_INSTALL_DIR}/SDL3-${SDL3_VERSION}/lib/x64")
target_link_libraries(ClusterLodTests PRIVATE meshoptimizer SDL3)
set_target_properties(ClusterLodTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/bin")
add_test(NAME ClusterLodTests COMMAND ClusterLodTests)

# ============================================================================
# ShaderMake Integration (offline HLSL compilation)
# ============================================================================

# Add NVIDIA ShaderMake tool as a subdirectory.
# Use in-project target so we can depend on it and resolve the executable per-config.
set(SHADERMAKE_TOOL OFF CACHE BOOL "Use ShaderMake as external tool" FORCE)
set(SHADERMAKE_FIND_COMPILERS ON CACHE BOOL "Enable compiler discovery" FORCE)
set(SHADERMAKE_FIND_FXC OFF)
set(SHADERMAKE_FIND_DXC OFF)

set(SHADER_CONFIG ${CMAKE_SOURCE_DIR}/src/shaders/shaders.cfg)
set(NRD_SHADER_CONFIG ${NRD_SRC_DIR}/Shaders/shaders.cfg)
set(SHADER_OUTPUT_DIR_DXIL  ${CMAKE_SOURCE_DIR}/bin/shaders/dxil)
file(MAKE_DIRECTORY ${SHADER_OUTPUT_DIR_DXIL})

# Resolve ShaderMake executable path per configuration when possible
if(TARGET ShaderMake)
    set(SHADERMAKE_PATH_GENEX $<TARGET_FILE:ShaderMake>)
else()
    set(SHADERMAKE_PATH_GENEX ${SHADERMAKE_PATH})
endif()

# Custom target to compile shaders offline with ShaderMake
add_custom_target(build_shaders

    # DXIL output for D3D12
    # -Whlsl-2026-compat warns about code whose meaning changes under HLSL 2026. Its
    # hlsl-legacy-literal sub-group is disabled: DXC 1.9.2609 also flags correct u-suffixed
    # literals above INT_MAX (0xFFF00000u), contradicting its own valid-literals.hlsl test, so
    # every remaining hit is a false positive. Revisit on the next DXC update; the rest of the
    # group (hlsl-2026-removed-keywords, hlsl-effects-syntax, ...) stays enabled.
    COMMAND ${SHADERMAKE_PATH_GENEX}
            -p DXIL
            --binaryBlob
            -D DXIL
            -c "${SHADER_CONFIG}"
            -o "${SHADER_OUTPUT_DIR_DXIL}"
            --embedPDB
            --compiler "${DXC_EXE}"
            --shaderModel 6_9
            --hlsl2021
            -D WITH_NRD=1
            -X "-enable-16bit-types"
            -X "-Whlsl-2026-compat -Wno-hlsl-legacy-literal"
            --include "${CMAKE_SOURCE_DIR}/src/shaders"
            --include "${CORTAO_SRC_DIR}/src/shaders"
            --include "${CMAKE_SOURCE_DIR}/external/rtxdi/Include"
            --include "${CMAKE_SOURCE_DIR}/external/nvrhi/include"
            --include "${CMAKE_SOURCE_DIR}/src/shaders/rtxdi/SharedShaderInclude"
            --include "${CMAKE_SOURCE_DIR}/external/SHARC/include"
            --relaxedInclude "pch.h"
            --relaxedInclude "cstddef"
            --relaxedInclude "stdint.h"
            --relaxedInclude "stddef.h"

    # DXIL output for D3D12 for NRD
    COMMAND ${SHADERMAKE_PATH_GENEX}
            -p DXIL
            --binaryBlob
            -D DXIL
            -c "${NRD_SHADER_CONFIG}"
            -o "${SHADER_OUTPUT_DIR_DXIL}"
            --embedPDB
            --compiler "${DXC_EXE}"
            --allResourcesBound
            --shaderModel 6_9
            --hlsl2021
            --include "${NRD_SRC_DIR}/Shaders"
            --include "${ML_SRC_DIR}"
            -D NRD_INTERNAL

    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    COMMENT "Compiling HLSL shaders to DXIL (D3D12) via ShaderMake"
)

# Ensure ShaderMake is built before running the shader compilation target
if(TARGET ShaderMake)
    add_dependencies(build_shaders ShaderMake)
endif()

# Shader compilation always runs before building the main executable
add_dependencies(${PROJECT_NAME} build_shaders)

# Convenience: show where ShaderMake.exe is located in the build logs
message(STATUS "ShaderMake executable: ${SHADERMAKE_PATH_GENEX}")

# ----------------------------------------------------------------------------
# Shader Resource Render Hardware Interface (SRRHI)
# ----------------------------------------------------------------------------
add_custom_target(build_srrhi
    COMMAND ${CMAKE_SOURCE_DIR}/bin/srrhi.exe
            -i "${CMAKE_SOURCE_DIR}/src/shaders"
            -o "${CMAKE_SOURCE_DIR}/src/shaders/srrhi"

    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    COMMENT "Generating SRRHI shader headers via srrhi.exe"
)

# compile srrhi.exe first
add_dependencies(build_srrhi srrhi)

# ssrhi always run before shader compilation
add_dependencies(build_shaders build_srrhi)

# ----------------------------------------------------------------------------
# ShaderIDsGenerator — generates src/shaders/ShaderIDs.h from .cfg files
# ----------------------------------------------------------------------------
add_subdirectory(ShaderIDsGenerator EXCLUDE_FROM_ALL)

add_custom_target(build_shaderids
    COMMAND $<TARGET_FILE:ShaderIDsGenerator>
            -i "${CMAKE_SOURCE_DIR}/src/shaders/shaders.cfg"
            -i "${CMAKE_SOURCE_DIR}/src/shaders/NRDShaders.cfg"
            -o "${CMAKE_SOURCE_DIR}/src/shaders/"

    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    COMMENT "Generating ShaderIDs.h via ShaderIDsGenerator"
)

# build ShaderIDsGenerator.exe before running it
add_dependencies(build_shaderids ShaderIDsGenerator)

# ShaderIDs.h must exist before the main project compiles
add_dependencies(${PROJECT_NAME} build_shaderids)
