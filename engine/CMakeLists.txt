# SPDX-License-Identifier: Apache-2.0
# Engine module registry: the single source of truth for module layers and dependencies
# (Charter §5). Declare bottom-up; kagami_add_module() rejects upward and disallowed
# same-layer edges, and the layering test checks #include directives against this graph.
# DEPS lists every module a module includes directly: include access is not transitive.

# Layer 0
kagami_add_module(NAME core LAYER 0)
# kagami/core/json.hpp wraps yyjson, so its users get yyjson through core.
target_link_libraries(kagami_core PRIVATE kagami_xxhash PUBLIC kagami_yyjson)
if(KAGAMI_ENABLE_TRACY)
    target_link_libraries(kagami_core PUBLIC Tracy::TracyClient)
    target_compile_definitions(kagami_core PUBLIC KAGAMI_ENABLE_TRACY=1)
endif()
kagami_add_module(NAME platform LAYER 0 DEPS core)
if(UNIX)
    include(KagamiLinuxPlatform)
    kagami_link_linux_platform(kagami_platform)
    target_link_libraries(kagami_platform PRIVATE kagami_liburing)
elseif(WIN32)
    target_link_libraries(kagami_platform PRIVATE imm32 ole32 shell32 uuid avrt dxgi)
endif()
kagami_add_module(NAME shader_lib LAYER 0 DEPS core)

# Layer 1
kagami_add_module(NAME rhi LAYER 1 DEPS core platform shader_lib)
# Vulkan headers, volk and VMA stay private: only engine/rhi/src may see them (Charter §5).
target_link_libraries(kagami_rhi PRIVATE kagami_volk kagami_vma)
if(KAGAMI_SHIPPING)
    target_compile_definitions(kagami_rhi PRIVATE KAGAMI_SHIPPING=1)
endif()

# External SDK only; the feature runtime must be installed separately.
set(KAGAMI_NGX_ROOT "" CACHE PATH "Optional NVIDIA DLSS SDK root (Linux x86-64)")
if(KAGAMI_NGX_ROOT)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
        message(FATAL_ERROR "KAGAMI_NGX_ROOT currently supports Linux x86-64 only")
    endif()
    target_include_directories(kagami_rhi SYSTEM PRIVATE "${KAGAMI_NGX_ROOT}/include")
    target_link_libraries(kagami_rhi PRIVATE "${KAGAMI_NGX_ROOT}/lib/Linux_x86_64/libnvsdk_ngx.a" ${CMAKE_DL_LIBS})
    set(KAGAMI_NGX_FEATURE_DIR "${KAGAMI_NGX_ROOT}/lib/Linux_x86_64/rel" CACHE PATH
        "Directory containing the installed NGX ray reconstruction runtime")
    target_compile_definitions(kagami_rhi PRIVATE KAGAMI_HAS_NGX=1
        "KAGAMI_NGX_FEATURE_DIR=L\"${KAGAMI_NGX_FEATURE_DIR}\"")
    file(GLOB kagami_ngx_runtimes "${KAGAMI_NGX_FEATURE_DIR}/libnvidia-ngx-dlss.so.*"
        "${KAGAMI_NGX_FEATURE_DIR}/libnvidia-ngx-dlssd.so.*")
    kagami_vendor_runtime(DLSS FILES ${kagami_ngx_runtimes} LICENSES "${KAGAMI_NGX_ROOT}/LICENSE.txt")
endif()
# A build of github.com/ZDisket/oidn3-vulkan (Apache-2.0): its source and its build directory.
set(KAGAMI_OIDN_SOURCE "" CACHE PATH "Optional Open Image Denoise 3 for Vulkan: source directory")
set(KAGAMI_OIDN_BUILD "" CACHE PATH "Optional Open Image Denoise 3 for Vulkan: build directory")
if(KAGAMI_OIDN_BUILD)
    target_include_directories(kagami_rhi SYSTEM PRIVATE "${KAGAMI_OIDN_SOURCE}/include"
        "${KAGAMI_OIDN_BUILD}/include" "${KAGAMI_OIDN_BUILD}/include/OpenImageDenoise")
    target_link_libraries(kagami_rhi PRIVATE "${KAGAMI_OIDN_BUILD}/libOpenImageDenoise.so")
    target_compile_definitions(kagami_rhi PRIVATE KAGAMI_HAS_OIDN=1)
endif()
# External SDK only, like the one above. AMD ships FSR as signed Windows DLLs.
set(KAGAMI_FSR_SDK_ROOT "" CACHE PATH "Optional AMD FSR SDK root, 2.4.0 or later (Windows x86-64)")
if(KAGAMI_FSR_SDK_ROOT)
    if(NOT WIN32)
        message(FATAL_ERROR "KAGAMI_FSR_SDK_ROOT supports Windows targets only")
    endif()
    set(kagami_fsr_kit "${KAGAMI_FSR_SDK_ROOT}/Kits/FidelityFX")
    target_include_directories(kagami_rhi SYSTEM PRIVATE "${kagami_fsr_kit}/api/include"
        "${kagami_fsr_kit}/upscalers/include" "${kagami_fsr_kit}/framegeneration/include")
    set(KAGAMI_FSR_RUNTIME_DIR "${kagami_fsr_kit}/signedbin" CACHE PATH
        "Directory containing amd_fidelityfx_upscaler_vk.dll and amd_fidelityfx_framegeneration_vk.dll")
    target_compile_definitions(kagami_rhi PRIVATE KAGAMI_HAS_FSR4=1
        "KAGAMI_FSR_RUNTIME_DIR=L\"${KAGAMI_FSR_RUNTIME_DIR}\"")
    kagami_vendor_runtime(FSR FILES "${KAGAMI_FSR_RUNTIME_DIR}/amd_fidelityfx_upscaler_vk.dll"
        "${KAGAMI_FSR_RUNTIME_DIR}/amd_fidelityfx_framegeneration_vk.dll"
        LICENSES "${kagami_fsr_kit}/docs/license.md")
endif()
# External SDK only, like the ones above.
set(KAGAMI_XESS_ROOT "" CACHE PATH "Optional Intel XeSS SDK root, 3.0.2 or later (Windows x86-64)")
if(KAGAMI_XESS_ROOT)
    if(NOT WIN32)
        message(FATAL_ERROR "KAGAMI_XESS_ROOT supports Windows targets only")
    endif()
    target_include_directories(kagami_rhi SYSTEM PRIVATE "${KAGAMI_XESS_ROOT}/inc")
    set(KAGAMI_XESS_RUNTIME_DIR "${KAGAMI_XESS_ROOT}/bin" CACHE PATH
        "Directory containing libxess.dll")
    target_compile_definitions(kagami_rhi PRIVATE KAGAMI_HAS_XESS=1
        "KAGAMI_XESS_RUNTIME_DIR=L\"${KAGAMI_XESS_RUNTIME_DIR}\"")
    kagami_vendor_runtime(XeSS FILES "${KAGAMI_XESS_RUNTIME_DIR}/libxess.dll"
        LICENSES "${KAGAMI_XESS_ROOT}/LICENSE.txt" "${KAGAMI_XESS_ROOT}/third-party-programs.txt")
endif()
kagami_add_module(NAME physics LAYER 1 DEPS core)
# Jolt stays private: the public API exposes only kagami ids and POD descriptors.
target_link_libraries(kagami_physics PRIVATE Jolt)
kagami_add_module(NAME animation LAYER 1 DEPS core shader_lib)
# ozz stays private: the public API exposes only matrices and POD records.
target_link_libraries(kagami_animation PRIVATE kagami_ozz)
kagami_add_module(NAME audio LAYER 1 DEPS core platform)
# Steam Audio and Opus stay private: the public API exposes only sounds, voices and samples.
target_link_libraries(kagami_audio PRIVATE kagami_steam_audio Opus::opus)
kagami_add_module(NAME navigation LAYER 1 DEPS core)
# Recast and Detour stay private: the public API exposes only tiles as bytes, and points.
target_link_libraries(kagami_navigation PRIVATE kagami_recast)

# Layer 2
kagami_add_module(NAME render_graph LAYER 2 DEPS core rhi)

# Layer 3
kagami_add_module(NAME renderer LAYER 3 DEPS core rhi render_graph shader_lib)
target_compile_definitions(kagami_renderer PRIVATE KAGAMI_SHIPPING=$<BOOL:${KAGAMI_SHIPPING}>)
kagami_add_module(NAME render_2d LAYER 3 DEPS core platform rhi render_graph shader_lib)
# The text stack stays private: the public API exposes only font ids, glyph indices and pixels.
target_link_libraries(kagami_render_2d PRIVATE kagami_harfbuzz kagami_sheenbidi kagami_msdfgen
    kagami_libunibreak)

# Layer 4
kagami_add_module(NAME runtime LAYER 4
    DEPS core platform shader_lib renderer render_2d physics animation audio
         navigation)
# Luau stays private: scripts reach the engine only through the script host (Charter §19.4).
target_link_libraries(kagami_runtime PRIVATE kagami_meshoptimizer Luau.VM Luau.Compiler)

# Layer 5
kagami_add_module(NAME agent_mcp LAYER 5 DEPS core platform rhi runtime renderer render_2d)
target_link_libraries(kagami_agent_mcp PRIVATE kagami_stb)
target_compile_definitions(kagami_agent_mcp PRIVATE KAGAMI_PROJECT_VERSION="${PROJECT_VERSION}")
