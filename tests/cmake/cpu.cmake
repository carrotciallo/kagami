# SPDX-License-Identifier: Apache-2.0
# CPU unit, tool, simulation, replay, UI and application tests (no GPU required).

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

# --- schema generator & asset cooker ------------------------------------------------------------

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

add_executable(kagami_cooker_tests tools/cooker_test.cpp tools/cook_motion_graph_test.cpp tools/cook_timeline_test.cpp tools/cook_sound_assets_test.cpp tools/cook_ies_test.cpp tools/cook_toon_test.cpp tools/cook_acoustic_test.cpp
    tools/cook_mesh_test.cpp tools/cook_environment_test.cpp
    tools/cook_subsurface_test.cpp tools/cook_collision_test.cpp tools/cook_animation_test.cpp
    tools/cook_audio_test.cpp tools/cook_script_test.cpp tools/cook_font_set_test.cpp
    tools/cook_navigation_test.cpp tools/export_test.cpp tools/material_and_prefab_cook_test.cpp)
target_include_directories(kagami_cooker_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_compile_definitions(kagami_cooker_tests PRIVATE KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts")
# CMP_Core decodes blocks for the error bounds; stb writes the PNG fixture.
target_link_libraries(kagami_cooker_tests
    PRIVATE kagami_cooker kagami_exporter kagami_cmp_core kagami_stb kagami_ozz_offline
            doctest::doctest_with_main)
kagami_configure_target(kagami_cooker_tests)
add_test(NAME cooker.unit COMMAND kagami_cooker_tests)

add_executable(kagami_stress7b_tests tools/stress7b_test.cpp)
target_link_libraries(kagami_stress7b_tests PRIVATE kagami_cooker doctest::doctest_with_main)
target_include_directories(kagami_stress7b_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
kagami_configure_target(kagami_stress7b_tests)
add_test(NAME tools.stress7b COMMAND kagami_stress7b_tests)

add_executable(kagami_tsnc_tests tools/tsnc_test.cpp)
target_link_libraries(kagami_tsnc_tests PRIVATE kagami_tsnc_lib kagami::runtime doctest::doctest_with_main)
kagami_configure_target(kagami_tsnc_tests)
add_test(NAME tools.tsnc.unit COMMAND kagami_tsnc_tests)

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
add_executable(kagami_platform_tests platform/platform_test.cpp platform/process_ipc_test.cpp)
target_link_libraries(kagami_platform_tests PRIVATE kagami::platform doctest::doctest_with_main)
target_include_directories(kagami_platform_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/platform/src"
                                                    "${CMAKE_CURRENT_SOURCE_DIR}/support")
kagami_configure_target(kagami_platform_tests)
add_test(NAME platform.unit COMMAND kagami_platform_tests)

add_executable(kagami_async_reader_tests platform/async_reader_test.cpp)
target_link_libraries(kagami_async_reader_tests PRIVATE kagami::platform doctest::doctest_with_main)
target_include_directories(kagami_async_reader_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
kagami_configure_target(kagami_async_reader_tests)
add_test(NAME platform.async_reader COMMAND kagami_async_reader_tests)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME platform.async_reader.pread COMMAND kagami_async_reader_tests)
    set_tests_properties(platform.async_reader.pread PROPERTIES ENVIRONMENT "KAGAMI_IO=pread")
endif()

# White-box: recorded evdev devices and HID reports drive the backend's OS-independent layer, so
# hot-plug handling is tested without hardware, root or uinput.
add_executable(kagami_gamepad_tests platform/gamepad_test.cpp)
target_link_libraries(kagami_gamepad_tests PRIVATE kagami::platform doctest::doctest_with_main)
target_include_directories(kagami_gamepad_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/platform/src")
kagami_configure_target(kagami_gamepad_tests)
add_test(NAME platform.gamepad COMMAND kagami_gamepad_tests)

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

    add_executable(kagami_wayland_clipboard_tests platform/wayland_clipboard_test.cpp)
    target_link_libraries(kagami_wayland_clipboard_tests PRIVATE kagami::platform
        doctest::doctest_with_main kagami_wayland_protocols PkgConfig::KAGAMI_WAYLAND_SERVER
        PkgConfig::KAGAMI_XKBCOMMON)
    target_include_directories(kagami_wayland_clipboard_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/engine/platform/src")
    kagami_configure_target(kagami_wayland_clipboard_tests)
    add_test(NAME platform.wayland.clipboard COMMAND kagami_wayland_clipboard_tests)
    set_tests_properties(platform.wayland.clipboard PROPERTIES TIMEOUT 10)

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

    # Opt-in (`ctest -L live`): a virtual uinput gamepad, visible to the whole session.
    add_executable(kagami_gamepad_uinput_tests platform/gamepad_uinput_test.cpp)
    target_link_libraries(kagami_gamepad_uinput_tests PRIVATE kagami::platform)
    kagami_configure_target(kagami_gamepad_uinput_tests)
    add_test(NAME platform.gamepad.uinput COMMAND kagami_gamepad_uinput_tests)
    set_tests_properties(platform.gamepad.uinput PROPERTIES SKIP_RETURN_CODE 77 LABELS live)
endif()

if(WIN32)
    # Creates a real Win32 window. Cross builds run it under Wine on a private headless Weston
    # (Wine's Wayland driver); native Windows runs it directly. The Win32 IME regression replaces
    # only the private composition-string reader.
    add_executable(kagami_win32_window_tests platform/win32_window_test.cpp)
    target_link_libraries(kagami_win32_window_tests PRIVATE
        kagami::platform doctest::doctest_with_main ole32 uuid)
    target_include_directories(kagami_win32_window_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/engine/platform/src")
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

# --- rhi, render_graph & renderer CPU unit tests ------------------------------------------------

# White-box tests of the Vulkan-free parts of engine/rhi/src.
add_executable(kagami_rhi_unit_tests rhi/rhi_unit_test.cpp)
target_link_libraries(kagami_rhi_unit_tests PRIVATE kagami::rhi doctest::doctest_with_main)
target_include_directories(kagami_rhi_unit_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/rhi/src")
kagami_configure_target(kagami_rhi_unit_tests)
add_test(NAME rhi.unit COMMAND kagami_rhi_unit_tests)

add_executable(kagami_render_graph_unit_tests render_graph/render_graph_unit_test.cpp)
target_link_libraries(kagami_render_graph_unit_tests PRIVATE
    kagami::render_graph doctest::doctest_with_main)
kagami_configure_target(kagami_render_graph_unit_tests)
add_test(NAME render_graph.unit COMMAND kagami_render_graph_unit_tests)

# White-box tests of the GPU-free auto-exposure, dynamic resolution and solid-view surface in engine/renderer.
add_executable(kagami_renderer_unit_tests renderer/dynamic_resolution_unit_test.cpp
    renderer/renderer_exposure_unit_test.cpp
    renderer/solid_view_cpu_test.cpp)
target_link_libraries(kagami_renderer_unit_tests PRIVATE kagami::renderer doctest::doctest_with_main)
target_include_directories(kagami_renderer_unit_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/renderer/src")
kagami_configure_target(kagami_renderer_unit_tests)
add_test(NAME renderer.unit COMMAND kagami_renderer_unit_tests)

add_executable(kagami_ldr_flip_tests renderer/ldr_flip_test.cpp)
target_link_libraries(kagami_ldr_flip_tests PRIVATE kagami_ldr_flip doctest::doctest_with_main)
kagami_configure_target(kagami_ldr_flip_tests)
add_test(NAME renderer.ldr_flip COMMAND kagami_ldr_flip_tests)

# CPU check on the compiled lighting kernels (no GPU): ray query objects per opaque entry point.
add_executable(kagami_shader_ray_query_tests renderer/shader_ray_query_test.cpp)
target_include_directories(kagami_shader_ray_query_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_link_libraries(kagami_shader_ray_query_tests PRIVATE doctest::doctest_with_main)
target_compile_definitions(kagami_shader_ray_query_tests PRIVATE KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}")
kagami_configure_target(kagami_shader_ray_query_tests)
add_dependencies(kagami_shader_ray_query_tests kagami_shaders)
add_test(NAME renderer.shader_ray_queries COMMAND kagami_shader_ray_query_tests)

# CPU check on compiled renderer shaders (no GPU): rejects Intel Arc B580 driver defects (#231).
add_executable(kagami_shader_driver_guards_tests renderer/shader_driver_guards_test.cpp)
target_include_directories(kagami_shader_driver_guards_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_link_libraries(kagami_shader_driver_guards_tests PRIVATE doctest::doctest_with_main)
target_compile_definitions(kagami_shader_driver_guards_tests PRIVATE KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}")
kagami_configure_target(kagami_shader_driver_guards_tests)
add_dependencies(kagami_shader_driver_guards_tests kagami_shaders)
add_test(NAME renderer.shader_driver_guards COMMAND kagami_shader_driver_guards_tests)

# --- render_2d -----------------------------------------------------------------------------------

add_executable(kagami_render_2d_tests render_2d/text_test.cpp)
target_link_libraries(kagami_render_2d_tests PRIVATE kagami::render_2d doctest::doctest_with_main)
target_compile_definitions(kagami_render_2d_tests PRIVATE
    KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts")
kagami_configure_target(kagami_render_2d_tests)
add_test(NAME render_2d.unit COMMAND kagami_render_2d_tests)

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
    render_2d/ui_tree_test.cpp render_2d/ui_interaction_test.cpp render_2d/ui_popup_test.cpp
    render_2d/ui_command_test.cpp render_2d/ui_list_test.cpp)
target_link_libraries(kagami_ui_tests PRIVATE kagami::render_2d doctest::doctest_with_main)
target_compile_definitions(kagami_ui_tests PRIVATE KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts")
kagami_configure_target(kagami_ui_tests)
add_test(NAME render_2d.ui COMMAND kagami_ui_tests)

# --- physics, animation, navigation & audio -----------------------------------------------------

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

add_executable(kagami_animation_tests animation/animation_set_test.cpp animation/ik_test.cpp)
target_link_libraries(kagami_animation_tests
    PRIVATE kagami::animation kagami_ozz_offline doctest::doctest_with_main)
kagami_configure_target(kagami_animation_tests)
add_test(NAME animation.unit COMMAND kagami_animation_tests)

add_executable(kagami_navigation_tests navigation/navmesh_test.cpp)
target_link_libraries(kagami_navigation_tests
    PRIVATE kagami::navigation doctest::doctest_with_main)
kagami_configure_target(kagami_navigation_tests)
add_test(NAME navigation.unit COMMAND kagami_navigation_tests)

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

add_executable(kagami_runtime_tests runtime/world_test.cpp runtime/edit_scene_test.cpp runtime/flurry_test.cpp runtime/assets_test.cpp runtime/ecs_test.cpp
    runtime/scene_io_test.cpp runtime/cooked_formats_test.cpp runtime/physics_world_test.cpp
    runtime/character_test.cpp runtime/collision_test.cpp runtime/framework_test.cpp
    runtime/joint_test.cpp runtime/level_test.cpp runtime/motion_test.cpp runtime/camera_test.cpp runtime/sequence_test.cpp
    runtime/audio_player_test.cpp runtime/soundtrack_test.cpp runtime/navigation_test.cpp
    runtime/script_test.cpp runtime/script_physics_test.cpp)
target_compile_definitions(kagami_runtime_tests
    PRIVATE KAGAMI_DEFAULT_HRTF="${PROJECT_SOURCE_DIR}/assets/audio/fabian.khrtf")
target_include_directories(kagami_runtime_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support"
    "${PROJECT_SOURCE_DIR}/engine/runtime/src")
target_link_libraries(kagami_runtime_tests PRIVATE kagami::runtime kagami_ozz_offline Luau.VM
    doctest::doctest_with_main)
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

add_executable(kagami_ui_runtime_tests runtime/ui_document_test.cpp runtime/ui_runtime_test.cpp)
target_link_libraries(kagami_ui_runtime_tests PRIVATE kagami::runtime doctest::doctest_with_main)
target_include_directories(kagami_ui_runtime_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_compile_definitions(kagami_ui_runtime_tests PRIVATE KAGAMI_FONT_DIR="${PROJECT_SOURCE_DIR}/assets/fonts")
kagami_configure_target(kagami_ui_runtime_tests)
add_test(NAME runtime.ui COMMAND kagami_ui_runtime_tests "--test-suite-exclude=ui-replay")
add_test(NAME runtime.input_replay.ui COMMAND kagami_ui_runtime_tests "--test-suite=ui-replay")

# --- agent_mcp & apps CPU tests -----------------------------------------------------------------

add_executable(kagami_agent_mcp_tests agent_mcp/perception_test.cpp agent_mcp/stdio_test.cpp
                                       agent_mcp/local_server_test.cpp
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

# Physics overflow stops unattended and window playback.
add_executable(kagami_app_physics_tests apps/physics_tick_test.cpp)
target_include_directories(kagami_app_physics_tests PRIVATE "${PROJECT_SOURCE_DIR}/apps/common")
target_link_libraries(kagami_app_physics_tests PRIVATE kagami::runtime doctest::doctest_with_main)
kagami_configure_target(kagami_app_physics_tests)
add_test(NAME apps.physics COMMAND kagami_app_physics_tests)

# A4 report semantics (synthetic CPU timestamps; no GPU required).
add_executable(kagami_mirror0_perf_tests
    apps/mirror0_perf_test.cpp "${PROJECT_SOURCE_DIR}/apps/mirror0/perf.cpp")
target_include_directories(kagami_mirror0_perf_tests PRIVATE "${PROJECT_SOURCE_DIR}/apps/mirror0"
    "${PROJECT_SOURCE_DIR}/apps/common")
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

# Camera tracks are validated before creating a device.
add_executable(kagami_mirror0_sequence_tests runtime/mirror0_sequence_test.cpp
    ../apps/mirror0/sequence.cpp)
target_link_libraries(kagami_mirror0_sequence_tests PRIVATE kagami::agent_mcp kagami_cooker kagami_stb
    doctest::doctest_with_main)
target_include_directories(kagami_mirror0_sequence_tests PRIVATE "${PROJECT_SOURCE_DIR}/apps/mirror0"
    "${PROJECT_SOURCE_DIR}/apps/common" "${CMAKE_CURRENT_SOURCE_DIR}/support"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools")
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

add_executable(kagami_widgets_tests apps/widgets_test.cpp apps/widgets_data_test.cpp
    apps/widgets_dock_test.cpp)
target_compile_definitions(kagami_widgets_tests PRIVATE
    KAGAMI_EDITOR_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansSC-Regular.otf"
    KAGAMI_NUMBER_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansMono-Regular.ttf")
target_link_libraries(kagami_widgets_tests PRIVATE kagami_widgets doctest::doctest_with_main)
kagami_configure_target(kagami_widgets_tests)
add_test(NAME apps.widgets COMMAND kagami_widgets_tests)

if(KAGAMI_DEBUG_OVERLAY)
    add_executable(kagami_debug_panel_tests apps/debug_panel_test.cpp
        ../apps/mirror0/debug_panel.cpp ../apps/common/frame_statistics.cpp)
    target_include_directories(kagami_debug_panel_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/apps/common" "${PROJECT_SOURCE_DIR}/apps/mirror0")
    target_compile_definitions(kagami_debug_panel_tests PRIVATE
        KAGAMI_EDITOR_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansSC-Regular.otf"
        KAGAMI_NUMBER_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansMono-Regular.ttf")
    target_link_libraries(kagami_debug_panel_tests PRIVATE kagami_widgets kagami::renderer
        doctest::doctest_with_main)
    kagami_configure_target(kagami_debug_panel_tests)
    add_test(NAME apps.debug_panel COMMAND kagami_debug_panel_tests)
endif()

add_executable(kagami_player_host_tests apps/player_host_test.cpp)
target_compile_definitions(kagami_player_host_tests PRIVATE
    KAGAMI_DIORAMA_SOURCE_DIR="${PROJECT_SOURCE_DIR}/assets/diorama")
target_link_libraries(kagami_player_host_tests PRIVATE kagami_player_host kagami_exporter
    kagami::runtime kagami::platform doctest::doctest_with_main)
kagami_configure_target(kagami_player_host_tests)
if(TARGET kagami_diorama_assets)
    target_compile_definitions(kagami_player_host_tests PRIVATE
        KAGAMI_DIORAMA_ASSET_DIR="${PROJECT_BINARY_DIR}/assets/diorama")
    target_sources(kagami_player_host_tests PRIVATE ../apps/diorama/input_track.cpp)
    target_include_directories(kagami_player_host_tests PRIVATE "${PROJECT_SOURCE_DIR}/apps")
    add_dependencies(kagami_player_host_tests kagami_diorama_assets)
endif()
add_test(NAME apps.player.host COMMAND kagami_player_host_tests)

add_executable(kagami_editor_core_tests apps/entity_edits_test.cpp
    apps/scene_document_test.cpp apps/scene_file_test.cpp apps/scene_prefabs_test.cpp
    apps/editor_core_extended_test.cpp apps/json_document_test.cpp)
target_compile_definitions(kagami_editor_core_tests PRIVATE
    KAGAMI_ASSET_DIR="${PROJECT_SOURCE_DIR}/assets")
target_include_directories(kagami_editor_core_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_link_libraries(kagami_editor_core_tests PRIVATE kagami_editor_core kagami::platform
    doctest::doctest_with_main)
kagami_configure_target(kagami_editor_core_tests)
add_test(NAME apps.editor.core COMMAND kagami_editor_core_tests)

add_executable(kagami_editor_shell_tests apps/editor_shell_test.cpp apps/editor_redraw_test.cpp
    apps/document_panel_test.cpp apps/inspector_test.cpp apps/viewport_test.cpp)
target_compile_definitions(kagami_editor_shell_tests PRIVATE
    KAGAMI_SOURCE_ROOT="${PROJECT_SOURCE_DIR}"
    KAGAMI_EDITOR_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansSC-Regular.otf"
    KAGAMI_NUMBER_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansMono-Regular.ttf")
target_link_libraries(kagami_editor_shell_tests PRIVATE kagami_editor_ui
    doctest::doctest_with_main)
kagami_configure_target(kagami_editor_shell_tests)
add_test(NAME apps.editor.shell COMMAND kagami_editor_shell_tests)
