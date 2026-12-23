# SPDX-License-Identifier: Apache-2.0
# Runnable executables (AGENTS.md §2).

add_executable(kagami_mirror0 mirror0/main.cpp mirror0/capture.cpp mirror0/denoiser_dump.cpp
    mirror0/fly_camera.cpp mirror0/loading_screen.cpp mirror0/options.cpp mirror0/perf.cpp mirror0/sequence.cpp mirror0/sound.cpp)
target_link_libraries(kagami_mirror0 PRIVATE kagami::agent_mcp)
target_compile_definitions(kagami_mirror0 PRIVATE
    KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
    KAGAMI_MIRROR0_ASSET_DIR="${KAGAMI_MIRROR0_ASSET_DIR}"
    KAGAMI_DEFAULT_HRTF="${PROJECT_SOURCE_DIR}/assets/audio/fabian.khrtf"
    KAGAMI_DEBUG_OVERLAY=$<BOOL:${KAGAMI_DEBUG_OVERLAY}>)
if(KAGAMI_DEBUG_OVERLAY)
    target_sources(kagami_mirror0 PRIVATE mirror0/debug_panel.cpp)
    target_link_libraries(kagami_mirror0 PRIVATE kagami_debug_overlay)
endif()
kagami_configure_target(kagami_mirror0)
add_dependencies(kagami_mirror0 kagami_shaders)
if(TARGET kagami_mirror0_assets)
    add_dependencies(kagami_mirror0 kagami_mirror0_assets)
endif()

add_executable(kagami_render_demo render_demo/main.cpp)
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
