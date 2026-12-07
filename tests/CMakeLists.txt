# SPDX-License-Identifier: Apache-2.0

# --- Repository policy checks (CMake script mode, no compiler involved) ------------------------

add_test(NAME repo.spdx
    COMMAND "${CMAKE_COMMAND}" -DKAGAMI_ROOT=${PROJECT_SOURCE_DIR}
            -P "${PROJECT_SOURCE_DIR}/cmake/KagamiCheckSpdx.cmake")

set(_kagami_module_map "${PROJECT_BINARY_DIR}/kagami_module_map.cmake")
set(_kagami_layering_script "${PROJECT_SOURCE_DIR}/cmake/KagamiCheckLayering.cmake")

add_test(NAME repo.layering
    COMMAND "${CMAKE_COMMAND}" -DKAGAMI_ROOT=${PROJECT_SOURCE_DIR}
            -DKAGAMI_MODULE_MAP=${_kagami_module_map} -P "${_kagami_layering_script}")

# Fixture trees: one that must pass, and injected violations that must each be rejected with the
# expected diagnostic (matching the message, not just a non-zero exit, so a broken checker
# cannot pass these tests).
set(_kagami_layering_fixtures "${CMAKE_CURRENT_SOURCE_DIR}/layering/fixtures")
set(_expect_clean "Layering check passed")
set(_expect_upward_include "engine/core/src/bad.cpp: 'core' may not include <kagami/rhi/")
set(_expect_same_layer_include "engine/rhi/src/bad.cpp: 'rhi' may not include <kagami/physics/")
set(_expect_vulkan_outside_rhi
    "engine/rhi/include/kagami/rhi/bad.hpp: <vulkan/vulkan.h> may only be included")
set(_expect_unknown_module "engine/utils: directory is not a declared module")
foreach(_case IN ITEMS clean upward_include same_layer_include vulkan_outside_rhi unknown_module)
    add_test(NAME repo.layering.fixture.${_case}
        COMMAND "${CMAKE_COMMAND}" -DKAGAMI_ROOT=${_kagami_layering_fixtures}/${_case}
                -DKAGAMI_MODULE_MAP=${_kagami_module_map} -P "${_kagami_layering_script}")
    string(REGEX REPLACE "([][.+*?()^$])" "\\\\\\1" _regex "${_expect_${_case}}")
    set_tests_properties(repo.layering.fixture.${_case} PROPERTIES PASS_REGULAR_EXPRESSION "${_regex}")
endforeach()

# --- Slang build rule and C++/Slang ABI ---------------------------------------------------------

kagami_add_slang_spirv(kagami_test_shaders SOURCES shader_lib/abi_probe.slang)

add_executable(kagami_shader_lib_tests shader_lib/abi_reflection_test.cpp)
target_link_libraries(kagami_shader_lib_tests PRIVATE
    kagami::shader_lib slang::slang doctest::doctest_with_main)
target_compile_definitions(kagami_shader_lib_tests PRIVATE
    KAGAMI_ABI_PROBE_SLANG_PATH="${CMAKE_CURRENT_SOURCE_DIR}/shader_lib/abi_probe.slang")
kagami_configure_target(kagami_shader_lib_tests)
add_dependencies(kagami_shader_lib_tests kagami_test_shaders)
kagami_copy_slang_runtime(kagami_shader_lib_tests)

add_test(NAME shader_lib.abi COMMAND kagami_shader_lib_tests)
