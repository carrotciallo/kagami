# SPDX-License-Identifier: Apache-2.0
# Headless Vulkan validation, image-quality, swapchain and end-to-end application GPU suites.

kagami_add_slang_spirv(kagami_rhi_test_shaders SOURCES
    rhi/shaders/ray_query.slang
    rhi/shaders/ray_query_sphere.slang
    rhi/shaders/bindless_sample.slang
    rhi/shaders/buffer_checksum.slang
    rhi/shaders/volume_texture.slang
    rhi/shaders/indirect.slang)
# Single-entry mesh and fragment stages for mesh pipelines (#231).
foreach(_entry IN ITEMS meshMain fragmentMain)
    kagami_add_slang_spirv(kagami_rhi_test_shaders_${_entry}
        SOURCES rhi/shaders/mesh_triangle.slang rhi/shaders/indirect.slang
        ENTRY ${_entry})
    add_dependencies(kagami_rhi_test_shaders kagami_rhi_test_shaders_${_entry})
endforeach()
kagami_add_slang_spirv(kagami_rhi_coop_matrix_shaders SOURCES rhi/shaders/dn_probe.slang
    CAPABILITIES spvCooperativeMatrixKHR)

# Environment shared by every GPU suite. Implicit layers (overlays, frame generators) are disabled
# so results do not depend on the host. The loader keeps driver and layer libraries mapped until
# exit: LeakSanitizer cannot see roots held by an unloaded library's globals and would report
# them as leaks, and unloaded frames cannot be symbolized. TSan reads the committed driver/loader
# suppressions (tests/support/tsan_suppressions.txt). Mesa's on-disk shader cache lives in this
# build tree, never the user's cache: every test case creates its own device and pipelines, and
# without the cache RADV recompiles them each time (~4 s per case for GPU-AV's instrumented
# shaders). Mesa keys entries by driver build, so a driver update cannot serve stale code. TSan
# builds keep it disabled: Mesa's cache worker threads use a pthread_barrier TSan reports as a race.
set(_kagami_gpu_test_env
    "VK_LOADER_LAYERS_DISABLE=~implicit~"
    "VK_LOADER_DISABLE_DYNAMIC_LIBRARY_UNLOADING=1")
if("thread" IN_LIST KAGAMI_SANITIZER)
    list(APPEND _kagami_gpu_test_env
         "MESA_SHADER_CACHE_DISABLE=true"
         "TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/support/tsan_suppressions.txt")
else()
    list(APPEND _kagami_gpu_test_env "MESA_SHADER_CACHE_DIR=${CMAKE_BINARY_DIR}/mesa-shader-cache")
endif()

# Validation passes (AGENTS.md §4.3). Synchronization validation runs every GPU suite. GPU-assisted
# validation runs all but the image-quality gates (the gpu-quality label): its instrumented shaders
# made them ~3x slower for no extra coverage, since the gpu-smoke cases already dispatch every
# renderer pass (renderer/renderer_coverage_test.cpp). Sanitizer builds run synchronization
# validation only; their GPU runs are for host-side sanitizer coverage.
if(KAGAMI_SANITIZER)
    set(_kagami_validation_passes sync)
else()
    set(_kagami_validation_passes sync gpuav)
endif()

# Keep two GPU lanes. Split the two long FIFO window passes across them and reserve both
# locks for performance measurements, which need an otherwise idle queue.

# Cooked Mirror-0 room (assets.mirror0.cook) for the runtime and MCP suites.
set(_kagami_mirror0_definitions KAGAMI_MIRROR0_ASSET_DIR="${KAGAMI_MIRROR0_ASSET_DIR}")

# The quality gates cache their Converge references in the build tree
# (support/reference_cache.hpp). These engine inputs, '|'-separated, are part of the key.
set(_kagami_reference_inputs "$<TARGET_FILE:kagami::core>|$<TARGET_FILE:kagami::rhi>")
string(APPEND _kagami_reference_inputs "|$<TARGET_FILE:kagami::render_graph>")
string(APPEND _kagami_reference_inputs "|$<TARGET_FILE:kagami::renderer>|${KAGAMI_SHADER_DIR}")
set(_kagami_reference_cache_definitions
    KAGAMI_REFERENCE_CACHE_DIR="${CMAKE_BINARY_DIR}/reference-cache")

# Every validation message is also logged ("vulkan validation: ..."). Tests check the count
# before tearing the device down; this pattern also fails a test for messages emitted during
# vkDestroyDevice/vkDestroyInstance (for example leaked objects), after the last check.
set(_kagami_validation_log_pattern "vulkan validation: ")

# GPU suites need a Vulkan 1.4 device with the Charter capability profile; they exit 77 (skip)
# without one unless KAGAMI_REQUIRE_GPU=1. Each runs once per validation pass (AGENTS.md §4.3).
# Cross builds do not have them: Wine's Vulkan path is not a validation target. FSR 4 and
# XeSS are the exception, which exist as Windows libraries only (docs/rendering.md §7.7–§7.8).
if(NOT CMAKE_CROSSCOMPILING OR KAGAMI_FSR_SDK_ROOT OR KAGAMI_XESS_ROOT)
    add_executable(kagami_rhi_gpu_tests
        rhi/rhi_gpu_main.cpp
        rhi/rhi_rendering_gpu_test.cpp
        rhi/rhi_ray_query_sphere_gpu_test.cpp
        rhi/rhi_execution_gpu_test.cpp
        rhi/rhi_resources_gpu_test.cpp
        rhi/rhi_commands_gpu_test.cpp
        rhi/rhi_tlas_benchmark_gpu_test.cpp
        rhi/rhi_coop_matrix_probe_gpu_test.cpp)
    target_link_libraries(kagami_rhi_gpu_tests PRIVATE kagami::render_graph doctest::doctest)
    target_compile_definitions(kagami_rhi_gpu_tests PRIVATE
        KAGAMI_RHI_SPIRV_DIR="${CMAKE_CURRENT_BINARY_DIR}/spirv")
    kagami_configure_target(kagami_rhi_gpu_tests)
    target_include_directories(kagami_rhi_gpu_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
    add_dependencies(kagami_rhi_gpu_tests kagami_rhi_test_shaders kagami_rhi_coop_matrix_shaders)
    foreach(_pass IN LISTS _kagami_validation_passes)
        add_test(NAME rhi.gpu.${_pass} COMMAND kagami_rhi_gpu_tests)
        set_tests_properties(rhi.gpu.${_pass} PROPERTIES
            SKIP_RETURN_CODE 77 LABELS gpu RESOURCE_LOCK gpu.other
            FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
            ENVIRONMENT "KAGAMI_TEST_VALIDATION=${_pass};${_kagami_gpu_test_env}")
    endforeach()

    add_executable(kagami_tsnc_gpu_tests
        rhi/rhi_gpu_main.cpp
        tools/tsnc_gpu_test.cpp)
    target_link_libraries(kagami_tsnc_gpu_tests PRIVATE kagami_tsnc_lib doctest::doctest)
    target_compile_definitions(kagami_tsnc_gpu_tests PRIVATE
        KAGAMI_RHI_SPIRV_DIR="${CMAKE_CURRENT_BINARY_DIR}/spirv"
        KAGAMI_TSNC_SHADER_DIR="${PROJECT_BINARY_DIR}/tools/spirv/tsnc/shaders")
    kagami_configure_target(kagami_tsnc_gpu_tests)
    target_include_directories(kagami_tsnc_gpu_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
    foreach(_pass IN LISTS _kagami_validation_passes)
        add_test(NAME tools.tsnc.gpu.${_pass} COMMAND kagami_tsnc_gpu_tests)
        set_tests_properties(tools.tsnc.gpu.${_pass} PROPERTIES
            SKIP_RETURN_CODE 77 LABELS gpu RESOURCE_LOCK gpu.other
            FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
            ENVIRONMENT "KAGAMI_TEST_VALIDATION=${_pass};${_kagami_gpu_test_env}")
    endforeach()

    # Render-graph suite. The transfer_queue variants expose RADV's dedicated transfer family,
    # so transfer-queue ownership transfers cross a third family (other drivers ignore it).
    kagami_add_slang_spirv(kagami_render_graph_test_shaders SOURCES
        render_graph/shaders/busy_loop.slang)
    add_executable(kagami_render_graph_gpu_tests
        render_graph/render_graph_gpu_sync_test.cpp
        render_graph/render_graph_gpu_aliasing_test.cpp)
    target_link_libraries(kagami_render_graph_gpu_tests PRIVATE
        kagami::render_graph doctest::doctest)
    target_compile_definitions(kagami_render_graph_gpu_tests PRIVATE
        KAGAMI_RHI_SPIRV_DIR="${CMAKE_CURRENT_BINARY_DIR}/spirv")
    kagami_configure_target(kagami_render_graph_gpu_tests)
    target_include_directories(kagami_render_graph_gpu_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
    add_dependencies(kagami_render_graph_gpu_tests
        kagami_rhi_test_shaders kagami_render_graph_test_shaders)
    foreach(_pass IN LISTS _kagami_validation_passes)
        foreach(_variant IN ITEMS default transfer_queue)
            set(_name render_graph.gpu.${_pass})
            set(_env "KAGAMI_TEST_VALIDATION=${_pass};${_kagami_gpu_test_env}")
            if(_variant STREQUAL "transfer_queue")
                string(APPEND _name ".transfer_queue")
                list(APPEND _env "RADV_PERFTEST=transfer_queue")
            endif()
            add_test(NAME ${_name} COMMAND kagami_render_graph_gpu_tests)
            set_tests_properties(${_name} PROPERTIES
                SKIP_RETURN_CODE 77 LABELS gpu RESOURCE_LOCK gpu.other
                FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
                ENVIRONMENT "${_env}")
        endforeach()
    endforeach()

    # Renderer suite: headless offscreen frames through the full Mirror-0 pass chain.
    add_executable(kagami_renderer_gpu_tests
        rhi/rhi_gpu_main.cpp
        renderer/renderer_gpu_test.cpp
        renderer/renderer_coverage_test.cpp
        renderer/renderer_color_test.cpp
        renderer/renderer_post_test.cpp
        renderer/renderer_exposure_test.cpp
        renderer/renderer_acoustics_test.cpp
        renderer/renderer_reference_test.cpp
        renderer/renderer_analytic_lights_test.cpp
        renderer/renderer_sky_test.cpp
        renderer/renderer_environment_test.cpp
        renderer/renderer_waves_test.cpp
        renderer/renderer_ies_test.cpp
        renderer/renderer_restir_test.cpp
        renderer/renderer_denoise_test.cpp
        renderer/renderer_mirror_light_test.cpp
        renderer/renderer_motion_test.cpp
        renderer/renderer_taau_test.cpp
        renderer/renderer_orthographic_test.cpp
        renderer/renderer_specular_test.cpp
        renderer/renderer_cache_test.cpp
        renderer/renderer_decal_test.cpp
        renderer/renderer_subsurface_test.cpp
        renderer/renderer_toon_edges_test.cpp
        renderer/renderer_toon_models_test.cpp
        renderer/renderer_toon_specular_test.cpp
        renderer/renderer_toon_through_hair_test.cpp
        renderer/renderer_toon_test.cpp
        renderer/renderer_dispersion_test.cpp
        renderer/renderer_geometry_test.cpp
        renderer/renderer_gather_test.cpp
        renderer/renderer_lod_test.cpp
        renderer/renderer_blas_test.cpp
        renderer/renderer_skinning_test.cpp
        renderer/renderer_brdf_test.cpp
        renderer/renderer_translucency_test.cpp
        renderer/renderer_glass_test.cpp
        renderer/renderer_fog_test.cpp
        renderer/renderer_fog_volumes_test.cpp
        renderer/renderer_lifetime_test.cpp
        renderer/renderer_unloading_test.cpp
        renderer/renderer_memory_fit_test.cpp
        renderer/renderer_upscaler_test.cpp
        renderer/renderer_frame_generation_test.cpp
        renderer/renderer_streaming_test.cpp
        renderer/renderer_page_streaming_test.cpp
        renderer/renderer_ui_test.cpp
        renderer/renderer_viewport_test.cpp
        renderer/renderer_text_test.cpp
        renderer/renderer_ui_tree_test.cpp
        renderer/renderer_ui_image_test.cpp
        renderer/renderer_ui_budget_test.cpp
        renderer/renderer_tsnc_test.cpp)
    # kagami::runtime only for buildMeshlets (the renderer uploads prebuilt meshlets);
    # kagami_cooker for the IES and environment cookers that feed their gates.
    target_link_libraries(kagami_renderer_gpu_tests PRIVATE kagami::renderer kagami::render_2d kagami::runtime
        kagami_cooker kagami_tsnc_lib kagami_stb kagami_ldr_flip kagami_glyph_raster doctest::doctest)
    target_compile_definitions(kagami_renderer_gpu_tests PRIVATE
        KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts"
        KAGAMI_RHI_SPIRV_DIR="${CMAKE_CURRENT_BINARY_DIR}/spirv"
        KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
        KAGAMI_TSNC_SHADER_DIR="${PROJECT_BINARY_DIR}/tools/spirv/tsnc/shaders"
        ${_kagami_reference_cache_definitions}
        KAGAMI_REFERENCE_CACHE_INPUTS="${_kagami_reference_inputs}")
    kagami_configure_target(kagami_renderer_gpu_tests)
    target_include_directories(kagami_renderer_gpu_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime" "${PROJECT_SOURCE_DIR}/engine/renderer/src")
    add_dependencies(kagami_renderer_gpu_tests kagami_shaders)
    foreach(_pass IN LISTS _kagami_validation_passes)
        add_test(NAME renderer.gpu.smoke.${_pass}
            COMMAND kagami_renderer_gpu_tests "--test-suite=gpu-smoke")
        set_tests_properties(renderer.gpu.smoke.${_pass} PROPERTIES
            SKIP_RETURN_CODE 77 LABELS "gpu;gpu-smoke" RESOURCE_LOCK gpu.renderer
            FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
            ENVIRONMENT "KAGAMI_TEST_VALIDATION=${_pass};${_kagami_gpu_test_env}")
        # The instrumented renderer suite exceeds the 300 s preset on RADV.
        # Bound the whole suite separately from the device's per-submission watchdog.
        if(_pass STREQUAL "gpuav")
            set_tests_properties(renderer.gpu.smoke.gpuav PROPERTIES TIMEOUT 900)
        endif()
    endforeach()
    # The ASan orbit gate alone takes about a minute. Run it on the shorter lane; the
    # complementary filters keep every non-smoke case in exactly one sync invocation.
    set(_quality_tests renderer.gpu.quality.sync)
    set(_quality_filter)
    if(KAGAMI_SANITIZER)
        set(_orbit_file "*renderer_specular_test.cpp")
        set(_quality_filter "--source-file-exclude=${_orbit_file}")
        add_test(NAME renderer.gpu.quality.orbit.sync COMMAND kagami_renderer_gpu_tests
            "--test-suite-exclude=gpu-smoke,gpu-perf" "--source-file=${_orbit_file}")
        list(APPEND _quality_tests renderer.gpu.quality.orbit.sync)
        set_tests_properties(renderer.gpu.quality.orbit.sync PROPERTIES RESOURCE_LOCK gpu.other)
    endif()
    add_test(NAME renderer.gpu.quality.sync
        COMMAND kagami_renderer_gpu_tests "--test-suite-exclude=gpu-smoke,gpu-perf" ${_quality_filter})
    set_tests_properties(renderer.gpu.quality.sync PROPERTIES RESOURCE_LOCK gpu.renderer)
    set_tests_properties(${_quality_tests} PROPERTIES
        SKIP_RETURN_CODE 77 LABELS "gpu;gpu-quality" TIMEOUT 1800
        FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
        ENVIRONMENT "KAGAMI_TEST_VALIDATION=sync;${_kagami_gpu_test_env}")

    # G-budget (docs/ui.md §8) measures GPU time, so it runs like runtime.gpu.perf below.
    if(NOT KAGAMI_SANITIZER)
        add_test(NAME renderer.gpu.perf COMMAND kagami_renderer_gpu_tests "--test-suite=gpu-perf")
        set_tests_properties(renderer.gpu.perf PROPERTIES
            SKIP_RETURN_CODE 77 LABELS "gpu;perf" RESOURCE_LOCK "gpu.renderer;gpu.other"
            ENVIRONMENT "KAGAMI_TEST_VALIDATION=off;${_kagami_gpu_test_env}")
    endif()

    # Cooks assets/mirror0 for the suites that load the room (FIXTURES_REQUIRED mirror0_assets).
    # Hosts without a usable device skip it like the GPU suites: hosted CI never pays for a cold
    # cook. The cook is incremental, so a warm run only hashes the sources.
    add_test(NAME assets.mirror0.cook
        COMMAND "${CMAKE_COMMAND}"
            "-DPROBE=$<TARGET_FILE:kagami_renderer_gpu_tests>" "-DCOOKER=$<TARGET_FILE:kagami_cook>"
            "-DSOURCE=${PROJECT_SOURCE_DIR}/assets/mirror0" "-DOUT=${KAGAMI_MIRROR0_ASSET_DIR}"
            "-DSEARCH=${KAGAMI_SAMPLE_MODEL_DIR}" -P "${CMAKE_CURRENT_SOURCE_DIR}/support/cook_mirror0.cmake")
    set_tests_properties(assets.mirror0.cook PROPERTIES
        SKIP_REGULAR_EXPRESSION "Mirror-0 cook skipped: no usable GPU" LABELS gpu
        RESOURCE_LOCK gpu.other FIXTURES_SETUP mirror0_assets ENVIRONMENT "${_kagami_gpu_test_env}")

    # Runtime suite: the Mirror-0 room through world, assets and frame builder.
    add_executable(kagami_runtime_gpu_tests
        rhi/rhi_gpu_main.cpp runtime/runtime_gpu_test.cpp runtime/environment_gpu_test.cpp
        runtime/asset_lifetime_gpu_test.cpp
        runtime/acoustics_gpu_test.cpp
        runtime/prefab_gpu_test.cpp runtime/motion_gpu_test.cpp runtime/camera_gpu_test.cpp runtime/mirror_gpu_test.cpp
        runtime/flurry_gpu_test.cpp runtime/unloading_gpu_test.cpp ../apps/common/loading_screen.cpp)
    # The hot-reload case cooks its own sources in-process.
    target_link_libraries(kagami_runtime_gpu_tests PRIVATE
        kagami::runtime kagami_cooker kagami_stb kagami_ldr_flip doctest::doctest)
    target_compile_definitions(kagami_runtime_gpu_tests PRIVATE
        KAGAMI_RHI_SPIRV_DIR="${CMAKE_CURRENT_BINARY_DIR}/spirv"
        KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
        KAGAMI_DEFAULT_HRTF="${PROJECT_SOURCE_DIR}/assets/audio/fabian.khrtf"
        KAGAMI_ACOUSTICS_SOURCE_DIR="${PROJECT_SOURCE_DIR}/assets/acoustics"
        KAGAMI_ACOUSTICS_SCENE="1f9dcd9c-b0de-5b32-9f7d-f2b346c7f3de"
        KAGAMI_DIORAMA_ASSET_DIR="${PROJECT_BINARY_DIR}/assets/diorama"
        ${_kagami_mirror0_definitions}
        ${_kagami_reference_cache_definitions}
        KAGAMI_REFERENCE_CACHE_INPUTS="${_kagami_reference_inputs}|$<TARGET_FILE:kagami::runtime>|${KAGAMI_MIRROR0_ASSET_DIR}")
    kagami_configure_target(kagami_runtime_gpu_tests)
    target_include_directories(kagami_runtime_gpu_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/support" "${CMAKE_CURRENT_SOURCE_DIR}/renderer"
        "${CMAKE_CURRENT_SOURCE_DIR}/tools" "${PROJECT_SOURCE_DIR}/apps/common" "${PROJECT_SOURCE_DIR}/engine/renderer/src")
    add_dependencies(kagami_runtime_gpu_tests kagami_shaders)
    if(TARGET kagami_diorama_assets)
        add_dependencies(kagami_runtime_gpu_tests kagami_diorama_assets)
    endif()
    foreach(_pass IN LISTS _kagami_validation_passes)
        add_test(NAME runtime.gpu.smoke.${_pass}
            COMMAND kagami_runtime_gpu_tests "--test-suite=gpu-smoke")
        set_tests_properties(runtime.gpu.smoke.${_pass} PROPERTIES
            SKIP_RETURN_CODE 77 LABELS "gpu;gpu-smoke" RESOURCE_LOCK gpu.other
            FIXTURES_REQUIRED mirror0_assets
            FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
            ENVIRONMENT "KAGAMI_TEST_VALIDATION=${_pass};${_kagami_gpu_test_env}")
    endforeach()
    add_test(NAME runtime.gpu.quality.sync
        COMMAND kagami_runtime_gpu_tests "--test-suite-exclude=gpu-smoke,gpu-perf")
    set_tests_properties(runtime.gpu.quality.sync PROPERTIES
        SKIP_RETURN_CODE 77 LABELS "gpu;gpu-quality" RESOURCE_LOCK gpu.other TIMEOUT 1800
        FIXTURES_REQUIRED mirror0_assets
        FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
        ENVIRONMENT "KAGAMI_TEST_VALIDATION=sync;${_kagami_gpu_test_env}")
    # The §7.3 controller gate measures GPU time like apps.mirror0.perf: alone on the GPU, without
    # validation (its CPU overhead idles and down-clocks the GPU), never under sanitizers. Its
    # frames run the same passes as the validated dynamic-resolution renderer case.
    if(NOT KAGAMI_SANITIZER)
        add_test(NAME runtime.gpu.perf COMMAND kagami_runtime_gpu_tests "--test-suite=gpu-perf")
        set_tests_properties(runtime.gpu.perf PROPERTIES
            SKIP_RETURN_CODE 77 LABELS "gpu;perf" RESOURCE_LOCK "gpu.renderer;gpu.other"
            FIXTURES_REQUIRED mirror0_assets TIMEOUT 1800
            ENVIRONMENT "KAGAMI_TEST_VALIDATION=off;${_kagami_gpu_test_env}")
    endif()

    # Phase 7b view gates on the cooked Stress-7b scene (docs/geometry.md §9). The cook is not in
    # ALL (kagami_stress7b_assets); without it the cases pass with a message. Sync validation only:
    # the scene takes about 11 GiB, which GPU-AV's instrumentation does not leave room for.
    add_executable(kagami_stress7b_gpu_tests
        rhi/rhi_gpu_main.cpp runtime/stress7b_gates_gpu_test.cpp
        runtime/stress7b_streaming_gpu_test.cpp)
    target_link_libraries(kagami_stress7b_gpu_tests PRIVATE
        kagami::runtime kagami_ldr_flip doctest::doctest)
    target_compile_definitions(kagami_stress7b_gpu_tests PRIVATE
        KAGAMI_RHI_SPIRV_DIR="${CMAKE_CURRENT_BINARY_DIR}/spirv"
        KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
        ${_kagami_mirror0_definitions}
        ${_kagami_reference_cache_definitions}
        KAGAMI_REFERENCE_CACHE_INPUTS="${_kagami_reference_inputs}"
        KAGAMI_STRESS7B_ASSET_DIR="${PROJECT_BINARY_DIR}/assets/stress7b")
    kagami_configure_target(kagami_stress7b_gpu_tests)
    target_include_directories(kagami_stress7b_gpu_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/support" "${CMAKE_CURRENT_SOURCE_DIR}/renderer")
    add_dependencies(kagami_stress7b_gpu_tests kagami_shaders)
    add_test(NAME stress7b.gpu.gates.sync
        COMMAND kagami_stress7b_gpu_tests "--test-case-exclude=G-io*")
    set_tests_properties(stress7b.gpu.gates.sync PROPERTIES
        SKIP_RETURN_CODE 77 LABELS "gpu;stress" RESOURCE_LOCK "gpu.renderer;gpu.other" TIMEOUT 3600
        FIXTURES_REQUIRED mirror0_assets
        FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
        ENVIRONMENT "KAGAMI_TEST_VALIDATION=sync;${_kagami_gpu_test_env}")
    # G-io bounds CPU frame time, so it needs an optimized build and, like runtime.gpu.perf, no
    # validation or sanitizers. G-evict streams over the same path under validation.
    if(NOT KAGAMI_SANITIZER AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
        foreach(_backend auto pread)
            add_test(NAME stress7b.gpu.io.${_backend}
                COMMAND kagami_stress7b_gpu_tests "--test-case=G-io*")
            set_tests_properties(stress7b.gpu.io.${_backend} PROPERTIES
                SKIP_RETURN_CODE 77 LABELS "gpu;perf;stress"
                RESOURCE_LOCK "gpu.renderer;gpu.other" TIMEOUT 3600
                ENVIRONMENT "KAGAMI_TEST_VALIDATION=off;KAGAMI_IO=${_backend};${_kagami_gpu_test_env}")
        endforeach()
    endif()

    # MCP suite: tools, transactions and perception against the rendered room.
    add_executable(kagami_agent_mcp_gpu_tests
        rhi/rhi_gpu_main.cpp
        agent_mcp/mcp_gpu_test.cpp
        agent_mcp/mcp_long_gpu_test.cpp
        agent_mcp/ui_gallery_gpu_test.cpp
        agent_mcp/mcp_gate_gpu_test.cpp
        apps/widgets_gpu_test.cpp)
    target_link_libraries(kagami_agent_mcp_gpu_tests PRIVATE
        kagami_widgets kagami::agent_mcp kagami_stb kagami_ldr_flip doctest::doctest)
    target_compile_definitions(kagami_agent_mcp_gpu_tests PRIVATE
        KAGAMI_RHI_SPIRV_DIR="${CMAKE_CURRENT_BINARY_DIR}/spirv"
        KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
        ${_kagami_mirror0_definitions}
        KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts"
        KAGAMI_UI_GALLERY_DOCUMENT="${CMAKE_CURRENT_SOURCE_DIR}/data/ui_gallery.ui.json"
        KAGAMI_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/goldens")
    if(KAGAMI_DEBUG_OVERLAY)
        target_sources(kagami_agent_mcp_gpu_tests PRIVATE apps/debug_panel_gpu_test.cpp
            ../apps/mirror0/debug_panel.cpp ../apps/common/frame_statistics.cpp)
        target_include_directories(kagami_agent_mcp_gpu_tests PRIVATE
            "${PROJECT_SOURCE_DIR}/apps/common" "${PROJECT_SOURCE_DIR}/apps/mirror0")
    endif()
    kagami_configure_target(kagami_agent_mcp_gpu_tests)
    target_include_directories(kagami_agent_mcp_gpu_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/support" "${CMAKE_CURRENT_SOURCE_DIR}/renderer"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime")
    add_dependencies(kagami_agent_mcp_gpu_tests kagami_shaders)
    foreach(_pass IN LISTS _kagami_validation_passes)
        add_test(NAME agent_mcp.gpu.smoke.${_pass}
            COMMAND kagami_agent_mcp_gpu_tests "--test-suite=gpu-smoke")
        set_tests_properties(agent_mcp.gpu.smoke.${_pass} PROPERTIES
            SKIP_RETURN_CODE 77 LABELS "gpu;gpu-smoke" RESOURCE_LOCK gpu.other
            FIXTURES_REQUIRED mirror0_assets
            FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
            ENVIRONMENT "KAGAMI_TEST_VALIDATION=${_pass};${_kagami_gpu_test_env}")
    endforeach()
    add_test(NAME agent_mcp.gpu.quality.sync
        COMMAND kagami_agent_mcp_gpu_tests "--test-suite-exclude=gpu-smoke")
    set_tests_properties(agent_mcp.gpu.quality.sync PROPERTIES
        SKIP_RETURN_CODE 77 LABELS "gpu;gpu-quality" RESOURCE_LOCK gpu.other TIMEOUT 1800
        FIXTURES_REQUIRED mirror0_assets
        FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
        ENVIRONMENT "KAGAMI_TEST_VALIDATION=sync;${_kagami_gpu_test_env}")

    if(UNIX)
        # Swapchain stress on a private headless Weston. Its GL renderer is required: RADV's
        # Wayland WSI waits for buffer release, which the pixman renderer never signals for dmabufs.
        add_executable(kagami_rhi_wayland_tests rhi/rhi_wayland_test.cpp)
        target_link_libraries(kagami_rhi_wayland_tests PRIVATE
            kagami::render_graph doctest::doctest)
        target_compile_definitions(kagami_rhi_wayland_tests PRIVATE
            KAGAMI_RHI_SPIRV_DIR="${CMAKE_CURRENT_BINARY_DIR}/spirv")
        kagami_configure_target(kagami_rhi_wayland_tests)
        target_include_directories(kagami_rhi_wayland_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
        foreach(_pass IN LISTS _kagami_validation_passes)
            # Probe for a device first; only then start the compositor.
            add_test(NAME rhi.wayland.${_pass}
                COMMAND sh -c "\"$1\" --probe-only && exec sh \"$2\" \"$1\"" sh
                        $<TARGET_FILE:kagami_rhi_wayland_tests>
                        "${CMAKE_CURRENT_SOURCE_DIR}/support/headless_wayland.sh")
            set(_wsi_lock gpu.other)
            if(_pass STREQUAL "gpuav")
                set(_wsi_lock gpu.renderer)
            endif()
            set_tests_properties(rhi.wayland.${_pass} PROPERTIES
                SKIP_RETURN_CODE 77 LABELS "gpu;display" RESOURCE_LOCK ${_wsi_lock}
                FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
                ENVIRONMENT
                "KAGAMI_TEST_VALIDATION=${_pass};${_kagami_gpu_test_env};KAGAMI_WESTON_RENDERER=gl")
            if(KAGAMI_SANITIZER)
                set_property(TEST rhi.wayland.${_pass} APPEND PROPERTY ENVIRONMENT
                             KAGAMI_LIBDECOR_FALLBACK=1)
            endif()
        endforeach()
    endif()
endif()

# --- apps GPU & render-demo golden tests --------------------------------------------------------

add_executable(kagami_render_demo_compare renderer/render_demo_compare.cpp)
target_link_libraries(kagami_render_demo_compare PRIVATE kagami_ldr_flip kagami::platform)
kagami_configure_target(kagami_render_demo_compare)

# The Mirror-0 viewer and render-demo end to end. Each test probes for a device first (exit 77
# skips without one).
if(UNIX)
    foreach(_pass IN LISTS _kagami_validation_passes)
        # Window and swapchain on a private headless Weston, never the developer's desktop. The
        # libdecor GTK plugin crashes without a seat there, so the built-in fallback is used.
        # Mailbox present: FIFO on headless Weston 15 blocks ~0.35 s per frame (120 frames took
        # 45-60 s); FIFO and vsync stay covered by rhi.wayland.
        add_test(NAME apps.mirror0.window.${_pass}
            COMMAND sh -c "\"$1\" --probe-only && exec sh \"$2\" \"$3\" --frames 120 --validation $4" sh
                    $<TARGET_FILE:kagami_rhi_wayland_tests>
                    "${CMAKE_CURRENT_SOURCE_DIR}/support/headless_wayland.sh"
                    $<TARGET_FILE:kagami_mirror0> ${_pass})
        set_tests_properties(apps.mirror0.window.${_pass} PROPERTIES
            SKIP_RETURN_CODE 77 LABELS "gpu;display" RESOURCE_LOCK gpu.other
            FIXTURES_REQUIRED mirror0_assets
            FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
            ENVIRONMENT "${_kagami_gpu_test_env};KAGAMI_WESTON_RENDERER=gl;KAGAMI_LIBDECOR_FALLBACK=1;MESA_VK_WSI_PRESENT_MODE=mailbox")
    endforeach()
    # MCP over real stdio: every request answered, no tool error, no validation message.
    # tests/support/mcp_smoke.cmake checks every response by id and the exit status.
    add_test(NAME apps.mirror0.mcp
        COMMAND sh -c "\"$1\" --probe-only && exec \"$2\" -DAPP=\"$3\" -DINPUT=\"$4\" -P \"$5\"" sh
                $<TARGET_FILE:kagami_renderer_gpu_tests> ${CMAKE_COMMAND} $<TARGET_FILE:kagami_mirror0>
                "${CMAKE_CURRENT_SOURCE_DIR}/data/mcp_smoke.jsonl"
                "${CMAKE_CURRENT_SOURCE_DIR}/support/mcp_smoke.cmake")
    set_tests_properties(apps.mirror0.mcp PROPERTIES
        SKIP_RETURN_CODE 77 LABELS gpu RESOURCE_LOCK gpu.other FIXTURES_REQUIRED mirror0_assets
        FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
        ENVIRONMENT "${_kagami_gpu_test_env}")
    # A4 budgets; timings are meaningless under sanitizers.
    if(NOT KAGAMI_SANITIZER)
        add_test(NAME apps.mirror0.perf
            COMMAND sh -c "\"$1\" --probe-only && exec \"$2\" --perf --frames 400" sh
                    $<TARGET_FILE:kagami_renderer_gpu_tests> $<TARGET_FILE:kagami_mirror0>)
        set_tests_properties(apps.mirror0.perf PROPERTIES
            SKIP_RETURN_CODE 77 LABELS "gpu;perf" RESOURCE_LOCK "gpu.renderer;gpu.other"
            FIXTURES_REQUIRED mirror0_assets
            ENVIRONMENT "${_kagami_gpu_test_env}")
    endif()
    # Fixed-scene offscreen diagnostic demo under both validation passes.
    foreach(_pass IN LISTS _kagami_validation_passes)
        add_test(NAME apps.render_demo.${_pass}
            COMMAND sh -c "\"$1\" --probe-only || exit $?; dir=\$(mktemp -d \"\${TMPDIR:-/tmp}/kagami-render-demo-test.XXXXXX\"); trap 'rm -rf \"\$dir\"' EXIT; \"$2\" --validation \"$3\" --output \"\$dir/out\"" sh
                    $<TARGET_FILE:kagami_renderer_gpu_tests> $<TARGET_FILE:kagami_render_demo> ${_pass})
        set_tests_properties(apps.render_demo.${_pass} PROPERTIES
            SKIP_RETURN_CODE 77 LABELS gpu RESOURCE_LOCK gpu.renderer
            FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
            ENVIRONMENT "${_kagami_gpu_test_env}")
    endforeach()
    foreach(_pass IN LISTS _kagami_validation_passes)
        add_test(NAME renderer.render_demo.golden.${_pass}
            COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/support/render_demo_golden.sh"
                $<TARGET_FILE:kagami_renderer_gpu_tests> $<TARGET_FILE:kagami_render_demo>
                $<TARGET_FILE:kagami_render_demo_compare>
                "${CMAKE_CURRENT_SOURCE_DIR}/data/render_demo_avocado.ppm" ${_pass})
        set_tests_properties(renderer.render_demo.golden.${_pass} PROPERTIES
            SKIP_RETURN_CODE 77 LABELS gpu RESOURCE_LOCK gpu.renderer
            FAIL_REGULAR_EXPRESSION "${_kagami_validation_log_pattern}"
            ENVIRONMENT "${_kagami_gpu_test_env}")
    endforeach()
endif()
