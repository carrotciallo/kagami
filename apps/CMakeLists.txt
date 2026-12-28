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

add_executable(kagami_mirror0 mirror0/main.cpp mirror0/capture.cpp mirror0/denoiser_dump.cpp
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
    target_sources(kagami_mirror0 PRIVATE mirror0/debug_panel.cpp common/ui_overlay.cpp)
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

# The editor (RFC 0006). Games never ship it.
if(NOT KAGAMI_SHIPPING)
    # Without GUI and GPU, so that tests cover it everywhere (§3.1).
    add_library(kagami_editor_core STATIC editor/core/component_rules.cpp
        editor/core/entity_edits.cpp editor/core/json_text.cpp editor/core/scene_document.cpp editor/core/scene_file.cpp)
    target_include_directories(kagami_editor_core PUBLIC editor/core)
    target_link_libraries(kagami_editor_core PUBLIC kagami::runtime PRIVATE kagami::platform)
    kagami_configure_target(kagami_editor_core)

    add_executable(kagami_editor editor/main.cpp editor/actions.cpp
        editor/field_values.cpp editor/inspector.cpp editor/labels.cpp editor/shell.cpp
        editor/shell_commands.cpp editor/shell_inspector.cpp editor/shell_outliner.cpp
        editor/shell_panels.cpp common/fly_camera.cpp common/ui_overlay.cpp)
    target_include_directories(kagami_editor PRIVATE common)
    target_link_libraries(kagami_editor PRIVATE kagami_editor_core kagami_widgets kagami_cooker
        kagami::runtime)
    target_compile_definitions(kagami_editor PRIVATE
        KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
        KAGAMI_EDITOR_ASSET_DIR="${PROJECT_BINARY_DIR}/assets/diorama"
        KAGAMI_TOOL_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansSC-Regular.otf"
        KAGAMI_NUMBER_FONT="${PROJECT_SOURCE_DIR}/assets/fonts/NotoSansMono-Regular.ttf")
    kagami_configure_target(kagami_editor)
    add_dependencies(kagami_editor kagami_shaders)
    if(TARGET kagami_diorama_assets)
        add_dependencies(kagami_editor kagami_diorama_assets)
    endif()
endif()
