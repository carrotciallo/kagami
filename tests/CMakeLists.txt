# SPDX-License-Identifier: Apache-2.0

# Script-driven tests launch target executables themselves; prepend the cross-compiling
# emulator (Wine in the mingw-cross preset), as add_test does for target commands.
set(_kagami_run "")
if(CMAKE_CROSSCOMPILING AND CMAKE_CROSSCOMPILING_EMULATOR)
    set(_kagami_run "${CMAKE_CROSSCOMPILING_EMULATOR};")
endif()

# Original LDR-FLIP image comparison (test-only, no NVIDIA FLIP dependency).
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

include("${CMAKE_CURRENT_LIST_DIR}/cmake/policy.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/cpu.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/gpu.cmake")
