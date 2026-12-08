# SPDX-License-Identifier: Apache-2.0
# Runnable executables (AGENTS.md §2).

add_executable(kagami_mirror0 mirror0/main.cpp mirror0/fly_camera.cpp mirror0/perf.cpp)
target_link_libraries(kagami_mirror0 PRIVATE kagami::agent_mcp)
target_compile_definitions(kagami_mirror0 PRIVATE
    KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
    KAGAMI_MIRROR0_ASSET_DIR="${KAGAMI_MIRROR0_ASSET_DIR}")
kagami_configure_target(kagami_mirror0)
add_dependencies(kagami_mirror0 kagami_shaders)
if(TARGET kagami_mirror0_assets)
    add_dependencies(kagami_mirror0 kagami_mirror0_assets)
endif()

add_executable(kagami_render_demo render_demo/main.cpp)
target_link_libraries(kagami_render_demo PRIVATE kagami::runtime)
target_compile_definitions(kagami_render_demo PRIVATE
    KAGAMI_SHADER_DIR="${KAGAMI_SHADER_DIR}"
    KAGAMI_SAMPLE_MODEL_DIR="${KAGAMI_SAMPLE_MODEL_DIR}")
kagami_configure_target(kagami_render_demo)
add_dependencies(kagami_render_demo kagami_shaders)
