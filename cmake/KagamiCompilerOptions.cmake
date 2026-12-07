# SPDX-License-Identifier: Apache-2.0
# Compiler, warning, sanitizer and floating-point policy (AGENTS.md §4.2, Charter §4).

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# C++ named modules are not used (AGENTS.md 4.5); skip P1689 scanning, which needs clang-scan-deps.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 14)
    message(FATAL_ERROR "GCC >= 14 is required (found ${CMAKE_CXX_COMPILER_VERSION}).")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19)
    message(FATAL_ERROR "Clang >= 19 is required (found ${CMAKE_CXX_COMPILER_VERSION}).")
elseif(MSVC AND MSVC_VERSION LESS 1944)
    message(FATAL_ERROR "MSVC >= 19.44 (VS 2022 17.14) is required (found ${MSVC_VERSION}).")
endif()

# Sanitizers apply to every target, including third-party code, so instrumentation is consistent.
if(KAGAMI_SANITIZER)
    if(MSVC)
        message(FATAL_ERROR "KAGAMI_SANITIZER is only supported with GCC/Clang.")
    endif()
    list(JOIN KAGAMI_SANITIZER "," _kagami_sanitizer_list)
    add_compile_options(-fsanitize=${_kagami_sanitizer_list} -fno-omit-frame-pointer
                        -fno-sanitize-recover=all)
    add_link_options(-fsanitize=${_kagami_sanitizer_list})
endif()

if(KAGAMI_ENABLE_CLANG_TIDY)
    find_program(KAGAMI_CLANG_TIDY_EXE NAMES clang-tidy REQUIRED)
endif()

# Applies Kagami's language, warning and analysis policy to a first-party target.
function(kagami_configure_target target)
    get_target_property(_type ${target} TYPE)
    if(_type STREQUAL "INTERFACE_LIBRARY")
        target_compile_features(${target} INTERFACE cxx_std_23)
        return()
    endif()

    target_compile_features(${target} PUBLIC cxx_std_23)
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)

    if(MSVC)
        target_compile_options(${target} PRIVATE
            /W4 /WX /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor /fp:precise)
    else()
        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic -Werror
            -Wshadow -Wconversion -Wsign-conversion -Wold-style-cast
            -Wnon-virtual-dtor -Woverloaded-virtual -Wnull-dereference
            -fno-fast-math)
    endif()

    if(KAGAMI_ENABLE_CLANG_TIDY)
        set_target_properties(${target} PROPERTIES CXX_CLANG_TIDY "${KAGAMI_CLANG_TIDY_EXE}")
    endif()
endfunction()

# Simulation code: no FP contraction, so results stay bit-exact within one binary/OS/ISA.
function(kagami_target_deterministic_fp target)
    get_target_property(_type ${target} TYPE)
    if(_type STREQUAL "INTERFACE_LIBRARY")
        return()
    endif()
    if(MSVC)
        target_compile_options(${target} PRIVATE /fp:precise)
    else()
        target_compile_options(${target} PRIVATE -ffp-contract=off)
    endif()
endfunction()
