# SPDX-License-Identifier: Apache-2.0
# Offline tools (AGENTS.md §2): schema generator and asset cooker. They may use any engine module;
# the engine never links them.

# --- Schema generator (docs/data_model.md §1) ----------------------------------------------------

add_executable(kagami_schemac
    schemac/main.cpp
    schemac/model.cpp
    schemac/emit_cpp.cpp
    schemac/emit_slang.cpp
    schemac/emit_json_schema.cpp)
target_link_libraries(kagami_schemac PRIVATE kagami::core kagami_yyjson)
kagami_configure_target(kagami_schemac)

# Schema files in dependency order (a struct must be declared before it is used).
set(KAGAMI_SCHEMAS
    engine/shader_lib/schema/aces.json
    engine/shader_lib/schema/scene.json
    engine/shader_lib/schema/passes.json
    engine/runtime/schema/components.json
    CACHE INTERNAL "Schema files, relative to the source root")

# Regenerates the committed outputs in the source tree; the schema.drift test checks them.
add_custom_target(kagami_schema
    COMMAND kagami_schemac --root "${PROJECT_SOURCE_DIR}" ${KAGAMI_SCHEMAS}
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    COMMENT "Regenerating schema outputs"
    VERBATIM)
