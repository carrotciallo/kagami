# SPDX-License-Identifier: Apache-2.0
# Repository policy checks and CMake-script test harnesses (no compiler or GPU involved).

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

# G-strip (docs/ui.md §8): release builds contain no debug panel.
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
    kagami_test_strip_detects(debug_panel kagami_mirror0 "the debug panel")
endif()
kagami_test_strip_detects(editor kagami_editor "the editor")
kagami_test_strip_detects(solid_view kagami_editor "the solid view")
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

# Committed generated files must equal a fresh generator run (docs/data_model.md §1). Cross builds
# skip it: the generator output does not depend on the target.
if(NOT CMAKE_CROSSCOMPILING)
    add_test(NAME schema.drift
        COMMAND kagami_schemac --check --root "${PROJECT_SOURCE_DIR}" ${KAGAMI_SCHEMAS})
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
