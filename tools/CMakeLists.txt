# SPDX-License-Identifier: Apache-2.0
# Offline tools (AGENTS.md §2): schema generator and asset cooker. They may use any engine module;
# the engine never links them.

# --- Schema generator (docs/data_model.md §1) ----------------------------------------------------

add_executable(kagami_schemac
    schemac/main.cpp
    schemac/model.cpp
    schemac/emit_cpp.cpp
    schemac/emit_cpp_serializer.cpp
    schemac/emit_slang.cpp
    schemac/emit_json_schema.cpp)
target_link_libraries(kagami_schemac PRIVATE kagami::core)
kagami_configure_target(kagami_schemac)

# Schema files in dependency order (a struct must be declared before it is used).
set(KAGAMI_SCHEMAS
    engine/shader_lib/schema/aces.json
    engine/shader_lib/schema/scene.json
    engine/shader_lib/schema/passes.json
    engine/shader_lib/schema/ui.json
    engine/runtime/schema/components.json
    engine/runtime/schema/cooked.json
    CACHE INTERNAL "Schema files, relative to the source root")

# Regenerates the committed outputs in the source tree; the schema.drift test checks them.
add_custom_target(kagami_schema
    COMMAND kagami_schemac --root "${PROJECT_SOURCE_DIR}" ${KAGAMI_SCHEMAS}
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    COMMENT "Regenerating schema outputs"
    VERBATIM)

# --- Asset cooker (docs/data_model.md §4) --------------------------------------------------------

add_library(kagami_cooker STATIC
    cooker/animation_keys.cpp
    cooker/clip_options.cpp
    cooker/ik_options.cpp
    cooker/cooker.cpp
    cooker/cook_asset.cpp
    cooker/cook_audio.cpp
    cooker/cook_scene.cpp
    cooker/cook_collision.cpp
    cooker/cook_acoustic.cpp
    cooker/cook_navigation.cpp
    cooker/cook_environment.cpp
    cooker/cook_font_set.cpp
    cooker/cook_ies.cpp
    cooker/cook_material.cpp
    cooker/cook_mesh.cpp
    cooker/cook_model.cpp
    cooker/cook_motion_graph.cpp
    cooker/cook_sound_assets.cpp
    cooker/cook_timeline.cpp
    cooker/cook_procmesh.cpp
    cooker/cook_texture.cpp
    cooker/cook_toon.cpp
    cooker/mesh_tangents.cpp
    cooker/ingest_animation.cpp
    cooker/ingest_gltf.cpp
    cooker/output.cpp
    cooker/root_motion.cpp)
target_include_directories(kagami_cooker PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/cooker")
target_link_libraries(kagami_cooker
    PUBLIC kagami::runtime kagami::animation kagami::audio kagami::platform kagami::core
    PRIVATE kagami_cgltf kagami_stb kagami_clusterlod kagami_cmp_core kagami_ozz_offline
        kagami_dr_wav Opus::opus)
kagami_configure_target(kagami_cooker)

add_executable(kagami_cook cooker/main.cpp)
target_link_libraries(kagami_cook PRIVATE kagami_cooker)
kagami_configure_target(kagami_cook)

# --- Exporter (docs/shipping.md §7) ---------------------------------------------------------------

add_library(kagami_exporter STATIC export/credits.cpp export/package.cpp)
target_include_directories(kagami_exporter PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/export")
target_link_libraries(kagami_exporter
    PUBLIC kagami::runtime kagami::core PRIVATE kagami_cooker kagami::platform)
kagami_configure_target(kagami_exporter)

add_executable(kagami_export export/main.cpp)
target_link_libraries(kagami_export PRIVATE kagami_exporter kagami_cooker kagami::platform)
kagami_configure_target(kagami_export)

# --- Cooked samples --------------------------------------------------------------------------------

# Cooks the Mirror-0 room for kagami_mirror0 (a cold cook encodes every texture). GPU tests
# set up their cooked fixture separately. This host-executable target is unavailable to cross builds.
if(NOT CMAKE_CROSSCOMPILING)
    add_custom_target(kagami_mirror0_assets
        COMMAND kagami_cook --source "${PROJECT_SOURCE_DIR}/assets/mirror0"
            --out "${KAGAMI_MIRROR0_ASSET_DIR}" --search-path "${KAGAMI_SAMPLE_MODEL_DIR}"
        COMMENT "Cooking assets/mirror0"
        VERBATIM)
    # The optical gallery scenes (docs/rendering.md §15), captured with
    # kagami_mirror0 --assets <dir> --scene gallery_<view> --capture <out>.
    add_custom_target(kagami_gallery_assets
        COMMAND kagami_cook --source "${PROJECT_SOURCE_DIR}/tests/renderer/gallery"
            --out "${PROJECT_BINARY_DIR}/assets/gallery" --search-path "${KAGAMI_SAMPLE_MODEL_DIR}"
        COMMENT "Cooking tests/renderer/gallery"
        VERBATIM)
    # A room and a hall with a turning door between them (docs/audio.md §7):
    # kagami_mirror0 --assets <dir> --scene acoustics.
    add_custom_target(kagami_acoustics_assets
        COMMAND kagami_cook --source "${PROJECT_SOURCE_DIR}/assets/acoustics"
            --out "${PROJECT_BINARY_DIR}/assets/acoustics"
        COMMENT "Cooking assets/acoustics"
        VERBATIM)
    # The levels of apps/diorama (docs/gameplay.md §11).
    add_custom_target(kagami_diorama_assets
        COMMAND kagami_cook --source "${PROJECT_SOURCE_DIR}/assets/diorama"
            --out "${PROJECT_BINARY_DIR}/assets/diorama"
            --search-path "${PROJECT_SOURCE_DIR}/assets/fonts"
        COMMENT "Cooking assets/diorama"
        VERBATIM)
endif()

target_sources(kagami_cooker PRIVATE cooker/terrain_mesh.cpp cooker/stress7b.cpp)

# --- Neural Texture Set Compression (TSNC: Vulkan 1.4 + Slang Auto-Diff) -------------------------

kagami_add_slang_spirv(kagami_tsnc_shaders
    SOURCES
        tsnc/shaders/tsnc_train.slang
        tsnc/shaders/tsnc_decode.slang
    INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/tsnc/shaders")

kagami_add_slang_spirv(kagami_tsnc_wmma_shaders
    SOURCES tsnc/shaders/tsnc_decode_wmma.slang
    INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/tsnc/shaders"
    CAPABILITIES spvCooperativeMatrixKHR)

add_library(kagami_tsnc_lib STATIC
    tsnc/tsnc_common.cpp
    tsnc/tsnc_encode.cpp
    tsnc/tsnc_decode.cpp)
target_include_directories(kagami_tsnc_lib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/tsnc")
target_link_libraries(kagami_tsnc_lib
    PUBLIC kagami::render_graph kagami::rhi kagami::core)
add_dependencies(kagami_tsnc_lib kagami_tsnc_shaders kagami_tsnc_wmma_shaders)
kagami_configure_target(kagami_tsnc_lib)

add_executable(kagami_tsnc tsnc/main.cpp)
target_link_libraries(kagami_tsnc PRIVATE kagami_tsnc_lib kagami_stb)
target_compile_definitions(kagami_tsnc PRIVATE
    KAGAMI_TSNC_SHADER_DIR="${CMAKE_CURRENT_BINARY_DIR}/spirv/tsnc/shaders")
kagami_configure_target(kagami_tsnc)

if(NOT CMAKE_CROSSCOMPILING)
    # The Bistro of kagami_bench (docs/bench.md §1): a download of 1.6 GB, and minutes of cooking.
    set(_bistro "${PROJECT_BINARY_DIR}/bench/kagami_bistro")
    add_custom_target(kagami_bench_bistro
        COMMAND ${CMAKE_COMMAND} "-DDIR=${_bistro}"
            -P "${PROJECT_SOURCE_DIR}/cmake/KagamiFetchBistro.cmake"
        COMMAND kagami_cook --source "${_bistro}/kagami-bistro/source"
            --out "${PROJECT_BINARY_DIR}/bench/bistro"
            --search-path "${_bistro}/kagami-bistro/content"
            --search-path "${PROJECT_SOURCE_DIR}/assets/fonts"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_bistro}/kagami-bistro/bistro.game.json"
            "${PROJECT_BINARY_DIR}/bench/bistro/game.json"
        COMMENT "Fetching and cooking the Bistro"
        VERBATIM)
    add_custom_target(kagami_stress7b_assets
        COMMAND kagami_cook --source "${PROJECT_SOURCE_DIR}/tests/renderer/stress7b"
            --out "${PROJECT_BINARY_DIR}/assets/stress7b"
        COMMENT "Cooking the full Stress-7b courtyard"
        VERBATIM)
endif()
