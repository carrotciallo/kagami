# SPDX-License-Identifier: Apache-2.0

# Script-driven tests launch target executables themselves; prepend the cross-compiling
# emulator (Wine in the mingw-cross preset), as add_test does for target commands.
set(_kagami_run "")
if(CMAKE_CROSSCOMPILING AND CMAKE_CROSSCOMPILING_EMULATOR)
    set(_kagami_run "${CMAKE_CROSSCOMPILING_EMULATOR};")
endif()

# --- Repository policy checks (CMake script mode, no compiler involved) ------------------------

add_test(NAME repo.spdx
    COMMAND "${CMAKE_COMMAND}" -DKAGAMI_ROOT=${PROJECT_SOURCE_DIR}
            -P "${PROJECT_SOURCE_DIR}/cmake/KagamiCheckSpdx.cmake")

# Third-party notices and asset licenses (docs/shipping.md §8).
add_test(NAME repo.notices
    COMMAND "${CMAKE_COMMAND}" -DKAGAMI_ROOT=${PROJECT_SOURCE_DIR}
            -DKAGAMI_DEPS=${PROJECT_BINARY_DIR}/_deps
            -P "${PROJECT_SOURCE_DIR}/cmake/KagamiNotices.cmake")
add_test(NAME repo.asset_licenses
    COMMAND "${CMAKE_COMMAND}" -DKAGAMI_ROOT=${PROJECT_SOURCE_DIR}
            -P "${PROJECT_SOURCE_DIR}/cmake/KagamiAssetLicenses.cmake")

# G-strip (docs/ui.md §8): release builds contain no Dear ImGui.
set(_strip_script "${PROJECT_SOURCE_DIR}/cmake/KagamiCheckStrip.cmake")
if(NOT KAGAMI_DEBUG_OVERLAY)
    add_test(NAME repo.strip
        COMMAND "${CMAKE_COMMAND}" -DKAGAMI_REQUIRED=$<TARGET_FILE:kagami_mirror0>
                -DKAGAMI_BINARY_DIR=${PROJECT_BINARY_DIR} -P "${_strip_script}")
endif()
# Shows that the check finds what the packages of games must not have (KagamiGame.cmake), in
# programs that do have it.
function(kagami_test_strip_detects what program message)
    add_test(NAME repo.strip.detects.${what}
        COMMAND "${CMAKE_COMMAND}" -DKAGAMI_REQUIRED=$<TARGET_FILE:${program}>
                -DKAGAMI_FORBIDDEN=${what} -DKAGAMI_PATHS=${PROJECT_BINARY_DIR} -P "${_strip_script}")
    set_tests_properties(repo.strip.detects.${what} PROPERTIES
        PASS_REGULAR_EXPRESSION "Strip check found:[ \n]+${message} in ")
endfunction()
kagami_test_strip_detects(mcp kagami_mirror0 "the MCP server")
kagami_test_strip_detects(paths kagami_mirror0 "build paths")
if(KAGAMI_DEBUG_OVERLAY)
    kagami_test_strip_detects(imgui kagami_mirror0 "Dear ImGui")
endif()
if(KAGAMI_ENABLE_TRACY)
    kagami_test_strip_detects(tracy kagami_mirror0 "Tracy")
endif()
if(NOT CMAKE_CROSSCOMPILING)
    kagami_test_strip_detects(slang kagami_shader_lib_tests "the Slang compiler")
endif()

set(_kagami_module_map "${PROJECT_BINARY_DIR}/kagami_module_map.cmake")
set(_kagami_layering_script "${PROJECT_SOURCE_DIR}/cmake/KagamiCheckLayering.cmake")

add_test(NAME repo.layering
    COMMAND "${CMAKE_COMMAND}" -DKAGAMI_ROOT=${PROJECT_SOURCE_DIR}
            -DKAGAMI_MODULE_MAP=${_kagami_module_map} -P "${_kagami_layering_script}")

# Fixture trees: one that must pass, and injected violations that must each be rejected with a
# non-zero exit *and* the expected diagnostic, so a checker that stops failing, or fails for an
# unrelated reason, cannot pass these tests.
add_test(NAME repo.layering.fixture.clean
    COMMAND "${CMAKE_COMMAND}" -DKAGAMI_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/layering/fixtures/clean
            -DKAGAMI_MODULE_MAP=${_kagami_module_map} -P "${_kagami_layering_script}")

set(_expect_upward_include "engine/core/src/bad.cpp: 'core' may not include <kagami/rhi/")
set(_expect_same_layer_include "engine/rhi/src/bad.cpp: 'rhi' may not include <kagami/physics/")
set(_expect_transitive_include
    "engine/render_graph/src/bad.cpp: 'render_graph' may not include <kagami/platform/")
set(_expect_relative_include "engine/core/src/bad.cpp: include \"../../rhi/[^\"]*\" uses a '..'")
set(_expect_backslash_include "engine/core/src/bad.cpp: 'core' may not include <kagami/rhi/device")
set(_expect_vulkan_outside_rhi
    "engine/rhi/include/kagami/rhi/bad.hpp: <vulkan/vulkan.h> may only be included")
set(_expect_vendor_prefixed "engine/renderer/src/bad.cpp: <volk/volk.h> may only be included")
set(_expect_misplaced_header
    "engine/rhi/include/device.hpp: public headers must live under engine/rhi/include/kagami/rhi/")
set(_expect_private_reach "apps/viewer/main.cpp: <engine/rhi/src/[^>]*> reaches into engine")
set(_expect_unknown_module "engine/utils: directory is not a declared module")
foreach(_case IN ITEMS upward_include same_layer_include transitive_include relative_include
                       backslash_include vulkan_outside_rhi vendor_prefixed misplaced_header
                       private_reach unknown_module)
    add_test(NAME repo.layering.fixture.${_case}
        COMMAND "${CMAKE_COMMAND}"
                "-DRUN=${CMAKE_COMMAND};-DKAGAMI_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/layering/fixtures/${_case};-DKAGAMI_MODULE_MAP=${_kagami_module_map};-P;${_kagami_layering_script}"
                "-DEXPECT=${_expect_${_case}}"
                -P "${PROJECT_SOURCE_DIR}/cmake/KagamiExpectFailure.cmake")
endforeach()

# --- Slang build rule and C++/Slang ABI ---------------------------------------------------------

kagami_add_slang_spirv(kagami_test_shaders SOURCES shader_lib/abi_probe.slang)

# The reflection test links the host Slang library, which a cross build cannot load; the C++/Slang
# ABI is cross-checked by the native Linux and MSVC builds instead.
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(kagami_shader_lib_tests shader_lib/abi_reflection_test.cpp)
    target_link_libraries(kagami_shader_lib_tests PRIVATE
        kagami::shader_lib slang::slang doctest::doctest_with_main)
    # The reflection session is configured from the same flags the shader build uses.
    list(JOIN KAGAMI_SLANG_FLAGS " " _kagami_slang_flags_string)
    target_compile_definitions(kagami_shader_lib_tests PRIVATE
        KAGAMI_ABI_PROBE_SLANG_PATH="${CMAKE_CURRENT_SOURCE_DIR}/shader_lib/abi_probe.slang"
        KAGAMI_SHADER_LIB_INCLUDE_DIR="${PROJECT_SOURCE_DIR}/engine/shader_lib/include"
        KAGAMI_SLANG_FLAGS="${_kagami_slang_flags_string}")
    kagami_configure_target(kagami_shader_lib_tests)
    add_dependencies(kagami_shader_lib_tests kagami_test_shaders)
    kagami_copy_slang_runtime(kagami_shader_lib_tests)

    add_test(NAME shader_lib.abi COMMAND kagami_shader_lib_tests)
endif()

# --- schema generator ---------------------------------------------------------------------------

add_executable(kagami_schemac_tests
    tools/schemac_test.cpp
    "${PROJECT_SOURCE_DIR}/tools/schemac/model.cpp"
    "${PROJECT_SOURCE_DIR}/tools/schemac/emit_cpp.cpp"
    "${PROJECT_SOURCE_DIR}/tools/schemac/emit_cpp_serializer.cpp"
    "${PROJECT_SOURCE_DIR}/tools/schemac/emit_slang.cpp"
    "${PROJECT_SOURCE_DIR}/tools/schemac/emit_json_schema.cpp")
target_include_directories(kagami_schemac_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_include_directories(kagami_schemac_tests PRIVATE "${PROJECT_SOURCE_DIR}/tools/schemac")
target_link_libraries(kagami_schemac_tests PRIVATE kagami::core doctest::doctest_with_main)
kagami_configure_target(kagami_schemac_tests)
add_test(NAME schemac.unit COMMAND kagami_schemac_tests)

# --- asset cooker --------------------------------------------------------------------------------

add_executable(kagami_cooker_tests tools/cooker_test.cpp tools/cook_motion_graph_test.cpp tools/cook_timeline_test.cpp tools/cook_sound_assets_test.cpp tools/cook_ies_test.cpp tools/cook_toon_test.cpp tools/cook_acoustic_test.cpp
    tools/cook_mesh_test.cpp
    tools/cook_subsurface_test.cpp tools/cook_collision_test.cpp tools/cook_animation_test.cpp
    tools/cook_audio_test.cpp tools/cook_script_test.cpp tools/cook_font_set_test.cpp
    tools/cook_navigation_test.cpp tools/export_test.cpp)
target_include_directories(kagami_cooker_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_compile_definitions(kagami_cooker_tests PRIVATE KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts")
# CMP_Core decodes blocks for the error bounds; stb writes the PNG fixture.
target_link_libraries(kagami_cooker_tests
    PRIVATE kagami_cooker kagami_exporter kagami_cmp_core kagami_stb kagami_ozz_offline
            doctest::doctest_with_main)
kagami_configure_target(kagami_cooker_tests)
add_test(NAME cooker.unit COMMAND kagami_cooker_tests)

# --- A4 report semantics (synthetic CPU timestamps; no GPU required) ------------------------------
add_executable(kagami_mirror0_perf_tests
    apps/mirror0_perf_test.cpp "${PROJECT_SOURCE_DIR}/apps/mirror0/perf.cpp")
target_include_directories(kagami_mirror0_perf_tests PRIVATE "${PROJECT_SOURCE_DIR}/apps/mirror0")
target_link_libraries(kagami_mirror0_perf_tests PRIVATE kagami::runtime)
kagami_configure_target(kagami_mirror0_perf_tests)
set(_kagami_completion_overlap "median 15[.]000 ms, p95 15[.]000 ms \\(2 intervals\\)")
set(_kagami_completion_gap "median 15[.]000 ms, p95 15[.]000 ms \\(1 intervals\\)")
set(_kagami_completion_single "unavailable \\(need two adjacent timed frames\\)")
set(_kagami_completion_reference "median 4[.]000 ms, p95 4[.]000 ms \\(2 intervals\\)")
set(_kagami_completion_slow "${_kagami_completion_single}")
set(_kagami_completion_floor "${_kagami_completion_single}")
foreach(_case IN ITEMS overlap gap single reference slow floor)
    set(_time 30) # The frame time leaves out what overlaps the previous frame.
    if(_case STREQUAL "overlap")
        set(_time 15)
    elseif(_case STREQUAL "reference")
        set(_time 4)
    endif()
    add_test(NAME apps.mirror0.perf_report.${_case} COMMAND kagami_mirror0_perf_tests ${_case})
    set_tests_properties(apps.mirror0.perf_report.${_case} PROPERTIES PASS_REGULAR_EXPRESSION
        "A4 GPU frame time: median ${_time}[.]000 ms, p95 ${_time}[.]000 ms.*A4 GPU frame span: median 30[.]000 ms, p95 30[.]000 ms.*A4 GPU completion interval: ${_kagami_completion_${_case}}"
        # PASS_REGULAR_EXPRESSION ignores exit codes; preserve budget and sanitizer failures.
        FAIL_REGULAR_EXPRESSION
        "unexpected A4 budget result;AddressSanitizer;UndefinedBehaviorSanitizer;runtime error:;ThreadSanitizer")
endforeach()

# Committed generated files must equal a fresh generator run (docs/data_model.md §1). Cross builds
# skip it: the generator output does not depend on the target.
if(NOT CMAKE_CROSSCOMPILING)
    add_test(NAME schema.drift
        COMMAND kagami_schemac --check --root "${PROJECT_SOURCE_DIR}" ${KAGAMI_SCHEMAS})
endif()

# --- core ----------------------------------------------------------------------------------------

add_executable(kagami_core_tests
    core/arena_handle_test.cpp
    core/hash_guid_io_test.cpp
    core/jobs_test.cpp
    core/math_color_test.cpp
    core/random_clock_test.cpp)
target_link_libraries(kagami_core_tests PRIVATE kagami::core doctest::doctest_with_main)
kagami_configure_target(kagami_core_tests)
add_test(NAME core.unit COMMAND kagami_core_tests)

add_executable(kagami_core_probe core/core_probe.cpp)
target_link_libraries(kagami_core_probe PRIVATE kagami::core)
kagami_configure_target(kagami_core_probe)

add_test(NAME core.determinism
    COMMAND "${CMAKE_COMMAND}" "-DRUN=${_kagami_run}$<TARGET_FILE:kagami_core_probe>;determinism" -DRUNS=3
            -P "${PROJECT_SOURCE_DIR}/cmake/KagamiCompareRuns.cmake")
add_test(NAME core.assert
    COMMAND "${CMAKE_COMMAND}" "-DRUN=${_kagami_run}$<TARGET_FILE:kagami_core_probe>;assert;${CMAKE_CURRENT_BINARY_DIR}/core_probe.log"
            "-DFILE=${CMAKE_CURRENT_BINARY_DIR}/core_probe.log"
            "-DEXPECT=error an error before it, number 1.*KAGAMI_ASSERT failed: zero == 1.*probe-triggered assertion"
            -P "${PROJECT_SOURCE_DIR}/cmake/KagamiExpectFailure.cmake")

# --- platform ------------------------------------------------------------------------------------

# White-box tests include private backend headers from engine/platform/src.
add_executable(kagami_platform_tests platform/platform_test.cpp)
target_link_libraries(kagami_platform_tests PRIVATE kagami::platform doctest::doctest_with_main)
target_include_directories(kagami_platform_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/platform/src"
                                                    "${CMAKE_CURRENT_SOURCE_DIR}/support")
kagami_configure_target(kagami_platform_tests)
add_test(NAME platform.unit COMMAND kagami_platform_tests)

if(UNIX)
    add_executable(kagami_wayland_color_tests platform/wayland_color_test.cpp)
    # render_2d for the input method round trip through a UI text field.
    target_link_libraries(kagami_wayland_color_tests PRIVATE kagami::platform kagami::render_2d
        doctest::doctest_with_main kagami_wayland_protocols PkgConfig::KAGAMI_WAYLAND_SERVER
        PkgConfig::KAGAMI_XKBCOMMON)
    target_include_directories(kagami_wayland_color_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/engine/platform/src" support)
    target_compile_definitions(kagami_wayland_color_tests PRIVATE
        KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts")
    kagami_configure_target(kagami_wayland_color_tests)
    add_test(NAME platform.wayland.color COMMAND kagami_wayland_color_tests)
    set_tests_properties(platform.wayland.color PROPERTIES TIMEOUT 10)

    # Maps a real window on the running compositor; skipped (exit 77) without WAYLAND_DISPLAY.
    add_executable(kagami_wayland_tests platform/wayland_window_test.cpp)
    target_link_libraries(kagami_wayland_tests PRIVATE
        kagami::platform doctest::doctest PkgConfig::KAGAMI_WAYLAND_CLIENT)
    target_include_directories(kagami_wayland_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/engine/platform/src")
    kagami_configure_target(kagami_wayland_tests)
    # Default: a private headless Weston, never the developer's session (skips without Weston).
    add_test(NAME platform.wayland
        COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/support/headless_wayland.sh"
                $<TARGET_FILE:kagami_wayland_tests>)
    set_tests_properties(platform.wayland PROPERTIES SKIP_RETURN_CODE 77 LABELS display)
    # Opt-in (`ctest -L live`): the running session, with real input devices required.
    add_test(NAME platform.wayland.live COMMAND kagami_wayland_tests)
    set_tests_properties(platform.wayland.live PROPERTIES
        SKIP_RETURN_CODE 77 LABELS "display;live" ENVIRONMENT KAGAMI_TEST_REQUIRE_INPUT=1)
    if(KAGAMI_SANITIZER)
        # libdecor's GTK/Cairo plugins are uninstrumented; use its built-in fallback plugin.
        set(_kagami_no_plugins "${CMAKE_CURRENT_BINARY_DIR}/libdecor-no-plugins")
        file(MAKE_DIRECTORY "${_kagami_no_plugins}")
        set_property(TEST platform.wayland APPEND PROPERTY ENVIRONMENT KAGAMI_LIBDECOR_FALLBACK=1)
        set_property(TEST platform.wayland.live APPEND PROPERTY ENVIRONMENT
                     "LIBDECOR_PLUGIN_DIR=${_kagami_no_plugins}")
    endif()
endif()

if(WIN32)
    # Creates a real Win32 window. Cross builds run it under Wine on a private headless Weston
    # (Wine's Wayland driver); native Windows runs it directly.
    add_executable(kagami_win32_window_tests platform/win32_window_test.cpp)
    target_link_libraries(kagami_win32_window_tests PRIVATE
        kagami::platform doctest::doctest_with_main)
    kagami_configure_target(kagami_win32_window_tests)
    if(CMAKE_CROSSCOMPILING)
        add_test(NAME platform.win32
            COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/support/headless_wayland.sh"
                    ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:kagami_win32_window_tests>)
    else()
        add_test(NAME platform.win32 COMMAND kagami_win32_window_tests)
    endif()
    set_tests_properties(platform.win32 PROPERTIES SKIP_RETURN_CODE 77 LABELS display)
endif()

# --- rhi -----------------------------------------------------------------------------------------

# White-box tests of the Vulkan-free parts of engine/rhi/src.
add_executable(kagami_rhi_unit_tests rhi/rhi_unit_test.cpp)
target_link_libraries(kagami_rhi_unit_tests PRIVATE kagami::rhi doctest::doctest_with_main)
target_include_directories(kagami_rhi_unit_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/rhi/src")
kagami_configure_target(kagami_rhi_unit_tests)
add_test(NAME rhi.unit COMMAND kagami_rhi_unit_tests)

# White-box tests of the GPU-free auto-exposure math in engine/renderer/src.
add_executable(kagami_renderer_unit_tests renderer/renderer_exposure_unit_test.cpp)
target_link_libraries(kagami_renderer_unit_tests PRIVATE kagami::renderer doctest::doctest_with_main)
target_include_directories(kagami_renderer_unit_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/renderer/src")
kagami_configure_target(kagami_renderer_unit_tests)
add_test(NAME renderer.unit COMMAND kagami_renderer_unit_tests)

# --- render_2d -----------------------------------------------------------------------------------

add_executable(kagami_render_2d_tests render_2d/text_test.cpp)
target_link_libraries(kagami_render_2d_tests PRIVATE kagami::render_2d doctest::doctest_with_main)
target_compile_definitions(kagami_render_2d_tests PRIVATE
    KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts")
kagami_configure_target(kagami_render_2d_tests)
add_test(NAME render_2d.unit COMMAND kagami_render_2d_tests)

# --- physics -------------------------------------------------------------------------------------

add_executable(kagami_physics_tests physics/physics_test.cpp physics/body_options_test.cpp
    physics/character_test.cpp physics/contact_test.cpp
    physics/joint_test.cpp physics/query_test.cpp
    physics/collider_test.cpp)
target_link_libraries(kagami_physics_tests PRIVATE kagami::physics doctest::doctest_with_main)
if(NOT KAGAMI_SANITIZER)
  target_compile_definitions(kagami_physics_tests PRIVATE KAGAMI_COUNT_ALLOCATIONS)
endif()
kagami_configure_target(kagami_physics_tests)
add_test(NAME physics.unit COMMAND kagami_physics_tests)

# Step time and the cost of contact events (P-perf): a measurement tool, not registered with ctest.
add_executable(kagami_physics_bench physics/step_bench.cpp)
target_link_libraries(kagami_physics_bench PRIVATE kagami::physics)
if(MINGW)
  # libstdc++ on Windows keeps std::print's terminal support in libstdc++exp.
  target_link_libraries(kagami_physics_bench PRIVATE stdc++exp)
endif()
kagami_configure_target(kagami_physics_bench)

# --- animation -----------------------------------------------------------------------------------

add_executable(kagami_animation_tests animation/animation_set_test.cpp animation/ik_test.cpp)
target_link_libraries(kagami_animation_tests
    PRIVATE kagami::animation kagami_ozz_offline doctest::doctest_with_main)
kagami_configure_target(kagami_animation_tests)
add_test(NAME animation.unit COMMAND kagami_animation_tests)

# --- navigation ----------------------------------------------------------------------------------

add_executable(kagami_navigation_tests navigation/navmesh_test.cpp)
target_link_libraries(kagami_navigation_tests
    PRIVATE kagami::navigation doctest::doctest_with_main)
kagami_configure_target(kagami_navigation_tests)
add_test(NAME navigation.unit COMMAND kagami_navigation_tests)

# --- audio ---------------------------------------------------------------------------------------

add_executable(kagami_audio_tests audio/mixer_test.cpp audio/reverb_test.cpp audio/cost_test.cpp audio/opus_test.cpp
    audio/output_test.cpp audio/realtime_probe.cpp)
target_include_directories(kagami_audio_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_link_libraries(kagami_audio_tests
    PRIVATE kagami::audio kagami_cooker doctest::doctest_with_main ${CMAKE_DL_LIBS})
target_compile_definitions(kagami_audio_tests
    PRIVATE KAGAMI_DEFAULT_HRTF="${PROJECT_SOURCE_DIR}/assets/audio/fabian.khrtf")
kagami_configure_target(kagami_audio_tests)
# A-underrun needs a mixer that is faster than real time on a busy machine too: not with sanitizers.
set(_kagami_audio_args "-tce=audio perf*")
if(KAGAMI_SANITIZER)
    set(_kagami_audio_args "-tce=audio perf*,*A-underrun*")
endif()
add_test(NAME audio.unit COMMAND kagami_audio_tests ${_kagami_audio_args})
# It measures time.
set_tests_properties(audio.unit PROPERTIES RUN_SERIAL ON)
# A-cost: a budget of the development machine, by hand in a release build (docs/audio.md §9).
add_test(NAME audio.perf COMMAND kagami_audio_tests "-tc=audio perf*")
set_tests_properties(audio.perf PROPERTIES LABELS "live;perf" RUN_SERIAL ON)
# By hand (`ctest -L soak`): 30 minutes on the sound card of the desktop. A slower build takes most of
# each period of the PipeWire graph, which other programs share, and its underruns say nothing.
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    add_test(NAME audio.soak COMMAND kagami_audio_tests "-tc=audio soak*" -ns)
    set_tests_properties(audio.soak PROPERTIES LABELS "live;soak" TIMEOUT 2100)
endif()

# --- runtime -------------------------------------------------------------------------------------

add_executable(kagami_runtime_tests runtime/world_test.cpp runtime/assets_test.cpp runtime/ecs_test.cpp
    runtime/scene_io_test.cpp runtime/cooked_formats_test.cpp runtime/physics_world_test.cpp
    runtime/character_test.cpp runtime/collision_test.cpp runtime/framework_test.cpp
    runtime/joint_test.cpp runtime/level_test.cpp runtime/motion_test.cpp runtime/camera_test.cpp runtime/sequence_test.cpp
    runtime/audio_player_test.cpp runtime/soundtrack_test.cpp runtime/navigation_test.cpp)
target_compile_definitions(kagami_runtime_tests
    PRIVATE KAGAMI_DEFAULT_HRTF="${PROJECT_SOURCE_DIR}/assets/audio/fabian.khrtf")
target_include_directories(kagami_runtime_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_link_libraries(kagami_runtime_tests PRIVATE kagami::runtime kagami_ozz_offline doctest::doctest_with_main)
kagami_configure_target(kagami_runtime_tests)
add_test(NAME runtime.unit COMMAND kagami_runtime_tests)

# Canonical-serialization and transaction benchmark: not a gate, a measurement tool (see the
# header comment of tests/runtime/canonical_bench.cpp). Run it directly; it is not registered with
# ctest because a wall-clock threshold would be machine-dependent.
add_executable(kagami_canonical_bench runtime/canonical_bench.cpp)
target_link_libraries(kagami_canonical_bench PRIVATE kagami::runtime)
if(MINGW)
  # libstdc++ on Windows keeps std::print's terminal support in libstdc++exp.
  target_link_libraries(kagami_canonical_bench PRIVATE stdc++exp)
endif()
kagami_configure_target(kagami_canonical_bench)

# Replay gate (Phase 5b; P-replay of docs/physics.md §9): record a 10-minute (36000-tick) physics
# session once, then replay it and its last tenth in three processes on the job system; each must
# match the recorded per-tick hashes and print the same digests. Sanitizer builds, up to 60 times
# slower, and MSVC Debug builds, which record only 170 ticks a second on a hosted runner, run 6000
# ticks, which still hold every kind of edit.
add_executable(kagami_replay_probe runtime/replay_probe.cpp)
target_link_libraries(kagami_replay_probe PRIVATE kagami::runtime kagami_ozz_offline)
kagami_configure_target(kagami_replay_probe)
set(_kagami_session "${CMAKE_CURRENT_BINARY_DIR}/replay_session.krpl")
set(_kagami_replay_ticks 36000)
if(KAGAMI_SANITIZER OR (MSVC AND CMAKE_BUILD_TYPE STREQUAL "Debug"))
  set(_kagami_replay_ticks 6000)
endif()
add_test(NAME runtime.replay.record
    COMMAND kagami_replay_probe record "${_kagami_session}" ${_kagami_replay_ticks})
set_tests_properties(runtime.replay.record PROPERTIES FIXTURES_SETUP replay_session)
add_test(NAME runtime.replay.determinism
    COMMAND "${CMAKE_COMMAND}"
            -DPARALLEL=ON
            "-DRUN=${_kagami_run}$<TARGET_FILE:kagami_replay_probe>;replay;${_kagami_session}" -DRUNS=3
            -P "${PROJECT_SOURCE_DIR}/cmake/KagamiCompareRuns.cmake")
set_tests_properties(runtime.replay.determinism PROPERTIES FIXTURES_REQUIRED replay_session)

# --- agent_mcp -----------------------------------------------------------------------------------

add_executable(kagami_agent_mcp_tests agent_mcp/perception_test.cpp agent_mcp/stdio_test.cpp
                                       agent_mcp/tools_test.cpp agent_mcp/ui_tools_test.cpp
                                       agent_mcp/physics_tools_test.cpp agent_mcp/audio_tools_test.cpp
                                       agent_mcp/script_tools_test.cpp)
target_compile_definitions(kagami_agent_mcp_tests
    PRIVATE KAGAMI_DEFAULT_HRTF="${PROJECT_SOURCE_DIR}/assets/audio/fabian.khrtf")
target_link_libraries(kagami_agent_mcp_tests PRIVATE
    kagami::agent_mcp kagami_ozz_offline kagami_stb doctest::doctest_with_main)
target_include_directories(kagami_agent_mcp_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support"
                                                          "${CMAKE_CURRENT_SOURCE_DIR}/runtime")
kagami_configure_target(kagami_agent_mcp_tests)
add_test(NAME agent_mcp.unit COMMAND kagami_agent_mcp_tests)

# --- render_graph -------------------------------------------------------------------------------

add_executable(kagami_render_graph_unit_tests render_graph/render_graph_unit_test.cpp)
target_link_libraries(kagami_render_graph_unit_tests PRIVATE
    kagami::render_graph doctest::doctest_with_main)
kagami_configure_target(kagami_render_graph_unit_tests)
add_test(NAME render_graph.unit COMMAND kagami_render_graph_unit_tests)

kagami_add_slang_spirv(kagami_rhi_test_shaders SOURCES
    rhi/shaders/mesh_triangle.slang
    rhi/shaders/ray_query.slang
    rhi/shaders/ray_query_sphere.slang
    rhi/shaders/bindless_sample.slang
    rhi/shaders/buffer_checksum.slang
    rhi/shaders/volume_texture.slang
    rhi/shaders/indirect.slang)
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

    # Diagnostics for issue #231: single-entry Slang modules, and the same mesh stages with
    # Position in a Block struct. spirv-as comes with the Vulkan SDK.
    find_program(KAGAMI_SPIRV_AS spirv-as HINTS "$ENV{VULKAN_SDK}/Bin" REQUIRED)
    foreach(_stage IN ITEMS meshMain fragmentMain)
        kagami_add_slang_spirv(kagami_diag_${_stage} ENTRY ${_stage} SOURCES
            rhi/shaders/mesh_triangle.slang rhi/shaders/mesh_triangle_plain.slang)
        add_dependencies(kagami_rhi_gpu_tests kagami_diag_${_stage})
    endforeach()
    set(_diag_outputs)
    foreach(_name IN ITEMS mesh_triangle_block mesh_triangle_plain_block)
        set(_source "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/${_name}.spvasm")
        set(_output "${CMAKE_CURRENT_BINARY_DIR}/spirv/rhi/shaders/${_name}.spv")
        add_custom_command(OUTPUT "${_output}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/spirv/rhi/shaders"
            COMMAND "${KAGAMI_SPIRV_AS}" --target-env spv1.6 "${_source}" -o "${_output}"
            DEPENDS "${_source}" VERBATIM)
        list(APPEND _diag_outputs "${_output}")
    endforeach()
    add_custom_target(kagami_diag_block DEPENDS ${_diag_outputs})
    add_dependencies(kagami_rhi_gpu_tests kagami_diag_block)
    foreach(_pass IN LISTS _kagami_validation_passes)
        add_test(NAME rhi.gpu.${_pass} COMMAND kagami_rhi_gpu_tests)
        set_tests_properties(rhi.gpu.${_pass} PROPERTIES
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
        renderer/renderer_ies_test.cpp
        renderer/renderer_restir_test.cpp
        renderer/renderer_denoise_test.cpp
        renderer/renderer_motion_test.cpp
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
        renderer/renderer_lifetime_test.cpp
        renderer/renderer_unloading_test.cpp
        renderer/renderer_memory_fit_test.cpp
        renderer/renderer_upscaler_test.cpp
        renderer/renderer_frame_generation_test.cpp
        renderer/renderer_streaming_test.cpp
        renderer/renderer_page_streaming_test.cpp
        renderer/renderer_ui_test.cpp
        renderer/renderer_text_test.cpp
        renderer/renderer_ui_tree_test.cpp
        renderer/renderer_ui_image_test.cpp
        renderer/renderer_ui_budget_test.cpp)
    # kagami::runtime only for buildMeshlets (the renderer uploads prebuilt meshlets);
    # kagami_cooker for the IES cooker that feeds the profile gates.
    target_link_libraries(kagami_renderer_gpu_tests PRIVATE kagami::renderer kagami::render_2d kagami::runtime
        kagami_cooker kagami_ldr_flip kagami_glyph_raster doctest::doctest)
    target_compile_definitions(kagami_renderer_gpu_tests PRIVATE
        KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts"
        KAGAMI_RHI_SPIRV_DIR="${CMAKE_CURRENT_BINARY_DIR}/spirv"
        KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
        ${_kagami_reference_cache_definitions}
        KAGAMI_REFERENCE_CACHE_INPUTS="${_kagami_reference_inputs}")
    if(KAGAMI_DEBUG_OVERLAY)
        target_sources(kagami_renderer_gpu_tests PRIVATE renderer/renderer_debug_overlay_test.cpp)
        target_link_libraries(kagami_renderer_gpu_tests PRIVATE kagami_debug_overlay)
    endif()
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
        rhi/rhi_gpu_main.cpp runtime/runtime_gpu_test.cpp runtime/asset_lifetime_gpu_test.cpp
        runtime/acoustics_gpu_test.cpp
        runtime/prefab_gpu_test.cpp runtime/motion_gpu_test.cpp runtime/camera_gpu_test.cpp
        runtime/unloading_gpu_test.cpp ../apps/common/loading_screen.cpp)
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
        agent_mcp/ui_gallery_gpu_test.cpp)
    target_link_libraries(kagami_agent_mcp_gpu_tests PRIVATE
        kagami::agent_mcp kagami_stb kagami_ldr_flip doctest::doctest)
    target_compile_definitions(kagami_agent_mcp_gpu_tests PRIVATE
        KAGAMI_RHI_SPIRV_DIR="${CMAKE_CURRENT_BINARY_DIR}/spirv"
        KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
        ${_kagami_mirror0_definitions}
        KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts"
        KAGAMI_UI_GALLERY_DOCUMENT="${CMAKE_CURRENT_SOURCE_DIR}/data/ui_gallery.ui.json"
        KAGAMI_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/goldens")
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

# --- apps ----------------------------------------------------------------------------------------

# The Mirror-0 viewer end to end. Each test probes for a device first (exit 77 skips without one).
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
endif()

# --- Phase 6: action-mapped input and gamepad backends (docs/input.md) -----------------------------

# White-box: recorded evdev devices and HID reports drive the backend's OS-independent layer, so
# hot-plug handling is tested without hardware, root or uinput.
add_executable(kagami_gamepad_tests platform/gamepad_test.cpp)
target_link_libraries(kagami_gamepad_tests PRIVATE kagami::platform doctest::doctest_with_main)
target_include_directories(kagami_gamepad_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/platform/src")
kagami_configure_target(kagami_gamepad_tests)
add_test(NAME platform.gamepad COMMAND kagami_gamepad_tests)

add_executable(kagami_actions_tests runtime/actions_test.cpp runtime/settings_test.cpp
    runtime/save_files_test.cpp)
target_include_directories(kagami_actions_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_link_libraries(kagami_actions_tests PRIVATE kagami::runtime doctest::doctest_with_main)
kagami_configure_target(kagami_actions_tests)
add_test(NAME runtime.actions COMMAND kagami_actions_tests)

# Gamepad replay gate: record a scripted session fed by a recorded evdev gamepad and keyboard
# events through ActionMapper, then replay it (full journal, and the action stream alone) in
# three processes with identical digests. Recording is repeated in three processes as well, so
# the raw-input-to-action mapping itself is shown deterministic.
add_executable(kagami_input_replay_probe runtime/input_replay_probe.cpp)
target_link_libraries(kagami_input_replay_probe PRIVATE kagami::runtime)
target_include_directories(kagami_input_replay_probe PRIVATE
    "${PROJECT_SOURCE_DIR}/engine/platform/src")
kagami_configure_target(kagami_input_replay_probe)
set(_kagami_input_session "${CMAKE_CURRENT_BINARY_DIR}/input_replay_session.krpl")
add_test(NAME runtime.input_replay.record
    COMMAND "${CMAKE_COMMAND}"
            "-DRUN=${_kagami_run}$<TARGET_FILE:kagami_input_replay_probe>;record;${_kagami_input_session};3600"
            -DRUNS=3 -P "${PROJECT_SOURCE_DIR}/cmake/KagamiCompareRuns.cmake")
set_tests_properties(runtime.input_replay.record PROPERTIES FIXTURES_SETUP input_replay_session)
add_test(NAME runtime.input_replay.determinism
    COMMAND "${CMAKE_COMMAND}"
            -DPARALLEL=ON
            "-DRUN=${_kagami_run}$<TARGET_FILE:kagami_input_replay_probe>;replay;${_kagami_input_session}"
            -DRUNS=3 -P "${PROJECT_SOURCE_DIR}/cmake/KagamiCompareRuns.cmake")
set_tests_properties(runtime.input_replay.determinism PROPERTIES
    FIXTURES_REQUIRED input_replay_session)
if(UNIX)
    # Opt-in (`ctest -L live`): a virtual uinput gamepad, visible to the whole session.
    add_executable(kagami_gamepad_uinput_tests platform/gamepad_uinput_test.cpp)
    target_link_libraries(kagami_gamepad_uinput_tests PRIVATE kagami::platform)
    kagami_configure_target(kagami_gamepad_uinput_tests)
    add_test(NAME platform.gamepad.uinput COMMAND kagami_gamepad_uinput_tests)
    set_tests_properties(platform.gamepad.uinput PROPERTIES SKIP_RETURN_CODE 77 LABELS live)
endif()

# Phase 6 Luau host.
target_sources(kagami_runtime_tests PRIVATE runtime/script_test.cpp runtime/script_physics_test.cpp)
target_include_directories(kagami_runtime_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/runtime/src")
target_link_libraries(kagami_runtime_tests PRIVATE Luau.VM)

# Phase 6 automated MCP gate.
if(TARGET kagami_agent_mcp_gpu_tests)
    target_sources(kagami_agent_mcp_gpu_tests PRIVATE agent_mcp/mcp_gate_gpu_test.cpp)
endif()

# --- Original LDR-FLIP and render-demo goldens (test-only, no NVIDIA FLIP dependency) --------------
add_library(kagami_ldr_flip STATIC support/ldr_flip.cpp)
target_include_directories(kagami_ldr_flip PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_link_libraries(kagami_ldr_flip PUBLIC kagami::core)
kagami_configure_target(kagami_ldr_flip)
# The scalar reference convolutions dominate Debug image comparisons. Keep the same FP
# and sanitizer flags, but inline the per-tap span/vector accesses in this test-only library.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU" AND NOT MSVC)
    target_compile_options(kagami_ldr_flip PRIVATE "$<$<CONFIG:Debug>:-O2>")
endif()

# Supersampled reference text for G-text, straight from the HarfBuzz outlines.
add_library(kagami_glyph_raster STATIC support/glyph_raster.cpp)
target_include_directories(kagami_glyph_raster PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_link_libraries(kagami_glyph_raster PUBLIC kagami::render_2d PRIVATE kagami_harfbuzz)
kagami_configure_target(kagami_glyph_raster)

add_executable(kagami_ldr_flip_tests renderer/ldr_flip_test.cpp)
target_link_libraries(kagami_ldr_flip_tests PRIVATE kagami_ldr_flip doctest::doctest_with_main)
kagami_configure_target(kagami_ldr_flip_tests)
add_test(NAME renderer.ldr_flip COMMAND kagami_ldr_flip_tests)

# CPU check on the compiled lighting kernels (no GPU): ray query objects per opaque entry point.
add_executable(kagami_shader_ray_query_tests renderer/shader_ray_query_test.cpp)
target_link_libraries(kagami_shader_ray_query_tests PRIVATE doctest::doctest_with_main)
target_compile_definitions(kagami_shader_ray_query_tests PRIVATE KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}")
kagami_configure_target(kagami_shader_ray_query_tests)
add_dependencies(kagami_shader_ray_query_tests kagami_shaders)
add_test(NAME renderer.shader_ray_queries COMMAND kagami_shader_ray_query_tests)

add_executable(kagami_render_demo_compare renderer/render_demo_compare.cpp)
target_link_libraries(kagami_render_demo_compare PRIVATE kagami_ldr_flip kagami::platform)
kagami_configure_target(kagami_render_demo_compare)

if(UNIX)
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

# The MCP smoke checker (apps.mirror0.mcp) on canned output: a valid run passes; a missing or
# duplicate response or a failing exit status is reported.
set(_kagami_smoke_check "${CMAKE_CURRENT_SOURCE_DIR}/support/mcp_smoke.cmake")
add_test(NAME tests.mcp_smoke_check.ok
    COMMAND ${CMAKE_COMMAND} -DOUTPUT_FILE=${CMAKE_CURRENT_SOURCE_DIR}/data/mcp_smoke_responses.jsonl
            -DEXIT_CODE=0 -P ${_kagami_smoke_check})
foreach(_case IN ITEMS "missing4|request 4: 0 responses" "duplicate3|request 3: 2 responses"
                       "responses|exit status 1")
    string(REPLACE "|" ";" _case "${_case}")
    list(GET _case 0 _file)
    list(GET _case 1 _expected)
    set(_exit 0)
    if(_file STREQUAL "responses")
        set(_exit 1)
    endif()
    add_test(NAME tests.mcp_smoke_check.${_file}_exit${_exit}
        COMMAND ${CMAKE_COMMAND} -DOUTPUT_FILE=${CMAKE_CURRENT_SOURCE_DIR}/data/mcp_smoke_${_file}.jsonl
                -DEXIT_CODE=${_exit} -P ${_kagami_smoke_check})
    set_tests_properties(tests.mcp_smoke_check.${_file}_exit${_exit} PROPERTIES
        PASS_REGULAR_EXPRESSION "${_expected}")
endforeach()

add_executable(kagami_stress7b_tests tools/stress7b_test.cpp)
target_link_libraries(kagami_stress7b_tests PRIVATE kagami_cooker doctest::doctest_with_main)
target_include_directories(kagami_stress7b_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
kagami_configure_target(kagami_stress7b_tests)
add_test(NAME tools.stress7b COMMAND kagami_stress7b_tests)

add_executable(kagami_async_reader_tests platform/async_reader_test.cpp)
target_link_libraries(kagami_async_reader_tests PRIVATE kagami::platform doctest::doctest_with_main)
target_include_directories(kagami_async_reader_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
kagami_configure_target(kagami_async_reader_tests)
add_test(NAME platform.async_reader COMMAND kagami_async_reader_tests)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME platform.async_reader.pread COMMAND kagami_async_reader_tests)
    set_tests_properties(platform.async_reader.pread PROPERTIES ENVIRONMENT "KAGAMI_IO=pread")
endif()

# The Win32 IME regression replaces only the private composition-string reader.
if(TARGET kagami_win32_window_tests)
    target_include_directories(kagami_win32_window_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/engine/platform/src")
    target_link_libraries(kagami_win32_window_tests PRIVATE ole32 uuid)
endif()

# Paragraph layout is CPU-only. Run upstream Unicode conformance using its exact pinned data.
add_executable(kagami_paragraph_tests render_2d/paragraph_test.cpp)
target_link_libraries(kagami_paragraph_tests PRIVATE kagami::render_2d doctest::doctest_with_main)
target_compile_definitions(kagami_paragraph_tests PRIVATE
    KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts")
kagami_configure_target(kagami_paragraph_tests)
add_test(NAME render_2d.paragraph COMMAND kagami_paragraph_tests)

# The upstream test driver also references word-break APIs, which the engine does not link.
add_executable(kagami_libunibreak_conformance
    "${KAGAMI_LIBUNIBREAK_DIR}/tests.c" "${KAGAMI_LIBUNIBREAK_DIR}/wordbreak.c")
target_link_libraries(kagami_libunibreak_conformance PRIVATE kagami_libunibreak)
add_test(NAME render_2d.line_break_conformance COMMAND kagami_libunibreak_conformance l LineBreakTest.txt)
add_test(NAME render_2d.grapheme_break_conformance COMMAND kagami_libunibreak_conformance g GraphemeBreakTest.txt)
set_tests_properties(render_2d.line_break_conformance render_2d.grapheme_break_conformance
    PROPERTIES WORKING_DIRECTORY "${KAGAMI_LIBUNIBREAK_DIR}")

# Retained UI is tested without a window or renderer.
add_executable(kagami_ui_tests render_2d/ui_layout_test.cpp render_2d/ui_text_field_test.cpp
    render_2d/ui_tree_test.cpp)
target_link_libraries(kagami_ui_tests PRIVATE kagami::render_2d doctest::doctest_with_main)
target_compile_definitions(kagami_ui_tests PRIVATE KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts")
kagami_configure_target(kagami_ui_tests)
add_test(NAME render_2d.ui COMMAND kagami_ui_tests)

add_executable(kagami_ui_runtime_tests runtime/ui_document_test.cpp runtime/ui_runtime_test.cpp)
target_link_libraries(kagami_ui_runtime_tests PRIVATE kagami::runtime doctest::doctest_with_main)
target_include_directories(kagami_ui_runtime_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_compile_definitions(kagami_ui_runtime_tests PRIVATE KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts")
kagami_configure_target(kagami_ui_runtime_tests)
add_test(NAME runtime.ui COMMAND kagami_ui_runtime_tests "--test-suite-exclude=ui-replay")
add_test(NAME runtime.input_replay.ui COMMAND kagami_ui_runtime_tests "--test-suite=ui-replay")

# Camera tracks are validated before creating a device.
add_executable(kagami_mirror0_sequence_tests runtime/mirror0_sequence_test.cpp
    ../apps/mirror0/sequence.cpp)
target_link_libraries(kagami_mirror0_sequence_tests PRIVATE kagami::agent_mcp
    doctest::doctest_with_main)
target_include_directories(kagami_mirror0_sequence_tests PRIVATE "${PROJECT_SOURCE_DIR}/apps/mirror0")
kagami_configure_target(kagami_mirror0_sequence_tests)
add_test(NAME apps.mirror0.sequence COMMAND kagami_mirror0_sequence_tests)

# The gameplay sample from recorded input (docs/gameplay.md §10, P-diorama), without a renderer.
if(TARGET kagami_diorama_assets)
    add_executable(kagami_diorama_tests runtime/diorama_test.cpp runtime/diorama_menu_test.cpp
        ../apps/diorama/input_track.cpp ../apps/diorama/menu.cpp)
    target_link_libraries(kagami_diorama_tests PRIVATE kagami::runtime doctest::doctest_with_main)
    target_include_directories(kagami_diorama_tests PRIVATE "${PROJECT_SOURCE_DIR}/apps/diorama"
        "${CMAKE_CURRENT_SOURCE_DIR}/support")
    target_compile_definitions(kagami_diorama_tests PRIVATE
        KAGAMI_DIORAMA_ASSET_DIR="${PROJECT_BINARY_DIR}/assets/diorama"
        KAGAMI_DIORAMA_SOURCE_DIR="${PROJECT_SOURCE_DIR}/assets/diorama")
    kagami_configure_target(kagami_diorama_tests)
    add_dependencies(kagami_diorama_tests kagami_diorama_assets)
    add_test(NAME apps.diorama COMMAND kagami_diorama_tests)
endif()
