# SPDX-License-Identifier: Apache-2.0
# Runnable executables (AGENTS.md §2).

if(NOT KAGAMI_SHIPPING)
    # The components of the editor and of the debug panels (RFC 0006 §5.1). No game links them.
    add_library(kagami_widgets STATIC common/widgets/choice.cpp common/widgets/color.cpp
        common/widgets/commands.cpp common/widgets/dock.cpp common/widgets/dock_drag.cpp common/widgets/dock_layout.cpp
        common/widgets/dock_text.cpp common/widgets/fields.cpp common/widgets/floating.cpp
        common/widgets/gallery.cpp common/widgets/gallery_data.cpp common/widgets/gallery_dock.cpp
        common/widgets/graph.cpp common/widgets/icons.cpp
        common/widgets/kit.cpp common/widgets/menu.cpp common/widgets/properties.cpp
        common/widgets/table.cpp)
    target_include_directories(kagami_widgets PUBLIC common/widgets PRIVATE common)
    target_link_libraries(kagami_widgets PUBLIC kagami::render_2d)
    kagami_configure_target(kagami_widgets)
endif()

add_executable(kagami_mirror0 mirror0/main.cpp mirror0/capture.cpp
    mirror0/options.cpp mirror0/perf.cpp mirror0/sequence.cpp common/fly_camera.cpp
    common/loading_screen.cpp common/sound.cpp)
target_include_directories(kagami_mirror0 PRIVATE common)
target_link_libraries(kagami_mirror0 PRIVATE kagami::agent_mcp)
target_compile_definitions(kagami_mirror0 PRIVATE
    KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
    KAGAMI_MIRROR0_ASSET_DIR="${KAGAMI_MIRROR0_ASSET_DIR}"
    KAGAMI_DEFAULT_HRTF="${PROJECT_SOURCE_DIR}/assets/audio/fabian.khrtf"
    KAGAMI_DEBUG_OVERLAY=$<BOOL:${KAGAMI_DEBUG_OVERLAY}>)
if(KAGAMI_DEBUG_OVERLAY)
    target_sources(kagami_mirror0 PRIVATE mirror0/debug_panel.cpp
        common/frame_statistics.cpp common/ui_overlay.cpp)
    target_link_libraries(kagami_mirror0 PRIVATE kagami_widgets)
    target_compile_definitions(kagami_mirror0 PRIVATE
        KAGAMI_TOOL_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansSC-Regular.otf"
        KAGAMI_NUMBER_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansMono-Regular.ttf")
endif()
kagami_configure_target(kagami_mirror0)
add_dependencies(kagami_mirror0 kagami_shaders)
if(TARGET kagami_mirror0_assets)
    add_dependencies(kagami_mirror0 kagami_mirror0_assets)
endif()

add_executable(kagami_render_demo render_demo/main.cpp)
target_include_directories(kagami_render_demo PRIVATE common)
target_link_libraries(kagami_render_demo PRIVATE kagami::runtime)
target_compile_definitions(kagami_render_demo PRIVATE
    KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
    KAGAMI_RENDER_DEMO_ASSET_DIR="${PROJECT_BINARY_DIR}/assets/render_demo")
kagami_configure_target(kagami_render_demo)
add_dependencies(kagami_render_demo kagami_shaders)
if(NOT CMAKE_CROSSCOMPILING)
    set(_render_demo_source_dir "${PROJECT_BINARY_DIR}/render_demo_source")
    file(MAKE_DIRECTORY "${_render_demo_source_dir}")
    file(WRITE "${_render_demo_source_dir}/Avocado.meta.json"
        "{\"guid\":\"f5e4d3c2-b1a0-4876-9abc-def012345678\",\"source\":\"Avocado.glb\"}\n")
    add_custom_target(kagami_render_demo_assets
        COMMAND kagami_cook --source "${_render_demo_source_dir}"
            --out "${PROJECT_BINARY_DIR}/assets/render_demo"
            --search-path "${KAGAMI_SAMPLE_MODEL_DIR}"
        COMMENT "Cooking render demo Avocado"
        VERBATIM)
    add_dependencies(kagami_render_demo kagami_render_demo_assets)
endif()

# The gameplay sample (docs/gameplay.md §11).
file(READ "${PROJECT_SOURCE_DIR}/assets/diorama/diorama.game.json" _diorama_game)
string(JSON _diorama_id GET "${_diorama_game}" id)
add_executable(kagami_diorama diorama/game.cpp diorama/input_track.cpp diorama/menu.cpp
    diorama/play.cpp diorama/self_test.cpp common/loading_screen.cpp common/sound.cpp)
target_include_directories(kagami_diorama PRIVATE common)
target_compile_definitions(kagami_diorama PRIVATE KAGAMI_DIORAMA_ID="${_diorama_id}")
if(KAGAMI_SHIPPING)
    target_sources(kagami_diorama PRIVATE diorama/main_shipping.cpp)
    target_link_libraries(kagami_diorama PRIVATE kagami::runtime)
    if(TARGET kagami_diorama_assets)
        kagami_package_game(kagami_diorama
            GAME "${PROJECT_SOURCE_DIR}/assets/diorama/diorama.game.json"
            ASSETS "${PROJECT_BINARY_DIR}/assets/diorama"
            ASSETS_TARGET kagami_diorama_assets)
    endif()
else()
    target_sources(kagami_diorama PRIVATE diorama/main.cpp diorama/frame_times.cpp)
    target_link_libraries(kagami_diorama PRIVATE kagami::agent_mcp)
    target_compile_definitions(kagami_diorama PRIVATE
        KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
        KAGAMI_DIORAMA_ASSET_DIR="${PROJECT_BINARY_DIR}/assets/diorama"
        KAGAMI_DEFAULT_HRTF="${PROJECT_SOURCE_DIR}/assets/audio/fabian.khrtf")
    if(TARGET kagami_diorama_assets)
        add_dependencies(kagami_diorama kagami_diorama_assets)
    endif()
endif()
kagami_configure_target(kagami_diorama)
add_dependencies(kagami_diorama kagami_shaders)

# Generic game host and standalone player (RFC 0006 §3.6, F9).
add_library(kagami_player_host STATIC
    player/config.cpp player/host.cpp player/input_track.cpp player/menu.cpp
    player/menu_controls.cpp player/play_session.cpp player/runner.cpp
    common/loading_screen.cpp common/sound.cpp)
target_include_directories(kagami_player_host PUBLIC player common)
target_link_libraries(kagami_player_host PUBLIC kagami_exporter kagami::runtime
    PRIVATE kagami::platform kagami::render_2d kagami::renderer kagami::rhi kagami::audio)
kagami_configure_target(kagami_player_host)

add_executable(kagami_player)
target_include_directories(kagami_player PRIVATE common)
target_link_libraries(kagami_player PRIVATE kagami_player_host kagami_exporter kagami::runtime)
if(KAGAMI_SHIPPING)
    target_sources(kagami_player PRIVATE player/main_shipping.cpp)
    kagami_player_kit(kagami_player)
else()
    target_sources(kagami_player PRIVATE player/main.cpp)
    target_compile_definitions(kagami_player PRIVATE
        KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
        KAGAMI_DEFAULT_HRTF="${PROJECT_SOURCE_DIR}/assets/audio/fabian.khrtf")
endif()
kagami_configure_target(kagami_player)
add_dependencies(kagami_player kagami_shaders)

# The benchmark (docs/bench.md).
if(NOT KAGAMI_SHIPPING)
    add_executable(kagami_bench bench/main.cpp bench/metrics.cpp bench/plan.cpp bench/report.cpp
        bench/run.cpp bench/stage.cpp bench/watch.cpp common/frame_statistics.cpp
        common/ui_overlay.cpp)
    target_link_libraries(kagami_bench PRIVATE kagami_player_host kagami_widgets kagami::agent_mcp
        kagami_yyjson)
    target_compile_definitions(kagami_bench PRIVATE
        KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
        KAGAMI_BENCH_DIR="${PROJECT_BINARY_DIR}/bench"
        KAGAMI_BENCH_PLAN="${PROJECT_SOURCE_DIR}/apps/bench/bistro.bench.json"
        KAGAMI_TOOL_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansSC-Regular.otf"
        KAGAMI_NUMBER_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansMono-Regular.ttf")
    kagami_configure_target(kagami_bench)
    add_dependencies(kagami_bench kagami_shaders)
endif()

# The editor (RFC 0006). Games never ship it.
if(NOT KAGAMI_SHIPPING)
    # Without GUI and GPU, so that tests cover it everywhere (§3.1).
    add_library(kagami_editor_core STATIC
        editor/core/asset_browser.cpp editor/core/component_rules.cpp
        editor/core/cook_service.cpp editor/core/entity_edits.cpp
        editor/core/gizmo.cpp editor/core/journal.cpp editor/core/json_document.cpp
        editor/core/json_text.cpp editor/core/doc_schema.cpp editor/core/doc_types.cpp
        editor/core/packager.cpp editor/core/prefab_edits.cpp editor/core/project.cpp
        editor/core/project_templates.cpp
        editor/core/scene_document.cpp editor/core/scene_file.cpp
        editor/core/scene_structs.cpp editor/core/view_lines.cpp
        editor/core/source_document.cpp editor/core/workspace.cpp)
    target_include_directories(kagami_editor_core PUBLIC editor/core common)
    target_link_libraries(kagami_editor_core PUBLIC kagami::runtime kagami_cooker kagami_exporter
        PRIVATE kagami::platform)
    kagami_configure_target(kagami_editor_core)

    # The panels, without a window or a device.
    add_library(kagami_editor_ui STATIC
        common/frame_statistics.cpp editor/agents_panel.cpp editor/assets_panel.cpp
        editor/console_panel.cpp
        editor/document_panel.cpp editor/document_view.cpp editor/sequence_view.cpp editor/graph_view.cpp
        editor/field_values.cpp editor/inspector.cpp editor/labels.cpp editor/shell.cpp
        editor/shell_commands.cpp editor/command_table.cpp editor/light_meter.cpp editor/shell_inspector.cpp editor/shell_outliner.cpp
        editor/shell_panels.cpp editor/viewport.cpp)
    target_include_directories(kagami_editor_ui PUBLIC editor common)
    target_link_libraries(kagami_editor_ui PUBLIC kagami_editor_core kagami_widgets
        kagami::renderer kagami::runtime)
    kagami_configure_target(kagami_editor_ui)

    add_executable(kagami_editor editor/main.cpp editor/actions.cpp editor/agents.cpp editor/asset_actions.cpp editor/asset_pictures.cpp
        editor/documents.cpp editor/packages.cpp editor/preview.cpp editor/play.cpp editor/rehearsal.cpp editor/ui_preview.cpp editor/audition.cpp editor/frame.cpp editor/session.cpp
        common/fly_camera.cpp common/ui_overlay.cpp)
    target_include_directories(kagami_editor PRIVATE common)
    target_link_libraries(kagami_editor PRIVATE kagami_editor_ui kagami_cooker
        kagami_exporter kagami_player_host kagami::agent_mcp kagami::runtime)
    target_compile_definitions(kagami_editor PRIVATE
        KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
        KAGAMI_DEFAULT_HRTF="${PROJECT_SOURCE_DIR}/assets/audio/fabian.khrtf"
        KAGAMI_ENGINE_LICENSES="${PROJECT_SOURCE_DIR}/assets/licenses.json"
        KAGAMI_PLAYER_KITS="${PROJECT_SOURCE_DIR}/build/ship/players"
        KAGAMI_WINDOWS_PLAYER_KITS="${PROJECT_SOURCE_DIR}/build/msvc-ship/players"
        KAGAMI_EDITOR_SAMPLE="${PROJECT_SOURCE_DIR}/assets/diorama"
        KAGAMI_EDITOR_ASSET_DIR="${PROJECT_BINARY_DIR}/assets/diorama"
        KAGAMI_EDITOR_SEARCH_DIR="${PROJECT_SOURCE_DIR}/assets/fonts"
        KAGAMI_TOOL_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansSC-Regular.otf"
        KAGAMI_NUMBER_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansMono-Regular.ttf")
    kagami_configure_target(kagami_editor)
    add_dependencies(kagami_editor kagami_shaders)
    if(TARGET kagami_diorama_assets)
        add_dependencies(kagami_editor kagami_diorama_assets)
    endif()
endif()
