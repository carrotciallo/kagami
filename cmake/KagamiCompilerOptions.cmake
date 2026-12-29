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

if(MSVC)
    # /RTC1 rejects /O2, which some third-party code needs in debug builds too
    # (KagamiDependencies.cmake). kagami_configure_target adds it back for first-party targets.
    string(REGEX REPLACE "/RTC[1csu]+" "" CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
    string(REGEX REPLACE "/RTC[1csu]+" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
endif()

# Shipped programs name no path of this machine and need no Visual C++ runtime. Their symbols go to a
# file of their own (KagamiGame.cmake). For third-party code too.
if(KAGAMI_SHIPPING AND MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
    cmake_path(NATIVE_PATH PROJECT_SOURCE_DIR _native_source)
    add_compile_options(/Zi "/d1trimfile:${_native_source}\\")
    add_link_options(/DEBUG /OPT:REF /OPT:ICF /PDBALTPATH:%_PDB%)
elseif(KAGAMI_SHIPPING)
    file(REAL_PATH "${PROJECT_BINARY_DIR}" _real_binary)
    # The last one that matches wins, and the build tree may lie in the source tree.
    add_compile_options(-g1 "-ffile-prefix-map=${PROJECT_SOURCE_DIR}/="
        "-ffile-prefix-map=${PROJECT_BINARY_DIR}/=" "-ffile-prefix-map=${_real_binary}/=")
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
    string(REGEX MATCH "^[0-9]+" _kagami_cxx_major "${CMAKE_CXX_COMPILER_VERSION}")
    find_program(KAGAMI_CLANG_TIDY_EXE NAMES clang-tidy clang-tidy-${_kagami_cxx_major} REQUIRED)
    set(_kagami_clang_tidy "${KAGAMI_CLANG_TIDY_EXE}")
    if(KAGAMI_CLANG_TIDY_CACHE)
        list(PREPEND _kagami_clang_tidy
             sh "${CMAKE_CURRENT_LIST_DIR}/clang_tidy_cached.sh" "${KAGAMI_CLANG_TIDY_CACHE}")
    endif()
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

    # FP contraction is disabled for every first-party target, not only simulation modules:
    # header-inline math from core is compiled into its consumers, and the determinism
    # contract (Charter §4) must not depend on which target instantiates it.
    if(MSVC)
        target_compile_options(${target} PRIVATE
            /W4 /WX /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor /fp:precise
            # C4324 reports padding added by alignas(); cache-line alignment is intentional.
            /wd4324
            $<$<CONFIG:Debug>:/RTC1>)
        if(_type STREQUAL "EXECUTABLE")
            # Makes UTF-8 the code page of the program: std::filesystem::path::string() throws for
            # what the code page lacks, and libstdc++ gives UTF-8 on every system.
            target_sources(${target} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/utf8.manifest")
        endif()
    else()
        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic -Werror
            -Wshadow -Wconversion -Wsign-conversion -Wold-style-cast
            -Wnon-virtual-dtor -Woverloaded-virtual
            # GCC's -Wnull-dereference is optimizer-driven and fires inside libstdc++ headers at
            # -O3 (GCC 14 <streambuf>); keep it on Clang, whose check is front-end based.
            $<$<CXX_COMPILER_ID:Clang>:-Wnull-dereference>
            # Descriptor structs (engine POD descs, Vulkan create-infos) are written with partial
            # designated initializers; omitted fields take their defaults by design. Both
            # compilers' -Wextra report every omission (GCC has no designated-only variant).
            $<$<CXX_COMPILER_ID:Clang>:-Wno-missing-designated-field-initializers>
            $<$<CXX_COMPILER_ID:GNU>:-Wno-missing-field-initializers>
            -fno-fast-math -ffp-contract=off)
    endif()

    if(KAGAMI_ENABLE_CLANG_TIDY)
        set_target_properties(${target} PROPERTIES CXX_CLANG_TIDY "${_kagami_clang_tidy}")
    endif()
endfunction()
