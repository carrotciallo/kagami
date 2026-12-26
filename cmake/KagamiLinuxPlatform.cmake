# SPDX-License-Identifier: Apache-2.0
# Linux system libraries for engine/platform (AGENTS.md §3.4: dynamically linked OS libraries).
#
# - wayland-client, xkbcommon: linked. X11 is not supported (Charter §1).
# - libudev: linked; gamepad enumeration and hot-plug notifications.
# - libdecor: headers only; the library is loaded at runtime with dlopen() and used only on
#   compositors without server-side decorations.
# - libpipewire, alsa-lib: headers only, loaded the same way (docs/audio.md §5).
# - Wayland protocol glue is generated with wayland-scanner from the installed wayland-protocols
#   into a separate C library, so the strict C++ warning set never applies to generated code.

enable_language(C)
find_package(PkgConfig REQUIRED)
pkg_check_modules(KAGAMI_WAYLAND_CLIENT REQUIRED IMPORTED_TARGET GLOBAL wayland-client>=1.22)
if(KAGAMI_BUILD_TESTS)
    pkg_check_modules(KAGAMI_WAYLAND_SERVER REQUIRED IMPORTED_TARGET GLOBAL wayland-server>=1.22)
endif()
pkg_check_modules(KAGAMI_XKBCOMMON REQUIRED IMPORTED_TARGET GLOBAL xkbcommon>=1.5)
pkg_check_modules(KAGAMI_LIBDECOR REQUIRED libdecor-0>=0.2)
pkg_check_modules(KAGAMI_PIPEWIRE REQUIRED libpipewire-0.3>=1.0)
pkg_check_modules(KAGAMI_ALSA REQUIRED alsa>=1.2)
pkg_check_modules(KAGAMI_LIBUDEV REQUIRED IMPORTED_TARGET GLOBAL libudev)
pkg_check_modules(KAGAMI_WAYLAND_PROTOCOLS REQUIRED wayland-protocols>=1.32)
pkg_get_variable(_kagami_wp_dir wayland-protocols pkgdatadir)
# Version 1.41 introduced color-management v1; 1.47 adds the v2 ready/changed events.
# Fetch XML data only on older systems, including Ubuntu 24.04's 1.34, and for programs that ship:
# their code is then the same everywhere, and its license comes with it.
if(KAGAMI_SHIPPING OR KAGAMI_WAYLAND_PROTOCOLS_VERSION VERSION_LESS 1.47)
    FetchContent_MakeAvailable(kagami_wayland_protocols_source)
    set(_kagami_wp_dir "${kagami_wayland_protocols_source_SOURCE_DIR}")
endif()
pkg_get_variable(_kagami_wayland_scanner wayland-scanner wayland_scanner)
if(NOT _kagami_wayland_scanner)
    find_program(_kagami_wayland_scanner wayland-scanner REQUIRED)
endif()

execute_process(COMMAND "${_kagami_wayland_scanner}" --version
    OUTPUT_VARIABLE _kagami_scanner_version ERROR_VARIABLE _kagami_scanner_version)
string(REGEX MATCH "[0-9]+[.][0-9]+[.][0-9]+" _kagami_scanner_version "${_kagami_scanner_version}")

# tablet-v2 moved from unstable/ to stable/ in wayland-protocols 1.43; cursor-shape needs it.
if(EXISTS "${_kagami_wp_dir}/stable/tablet/tablet-v2.xml")
    set(_kagami_tablet_xml "stable/tablet/tablet-v2.xml")
else()
    set(_kagami_tablet_xml "unstable/tablet/tablet-unstable-v2.xml")
endif()

set(_kagami_wayland_protocols
    staging/color-management/color-management-v1.xml
    stable/xdg-shell/xdg-shell.xml
    stable/viewporter/viewporter.xml
    unstable/xdg-decoration/xdg-decoration-unstable-v1.xml
    staging/fractional-scale/fractional-scale-v1.xml
    unstable/relative-pointer/relative-pointer-unstable-v1.xml
    unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
    unstable/input-timestamps/input-timestamps-unstable-v1.xml
    unstable/text-input/text-input-unstable-v3.xml
    staging/cursor-shape/cursor-shape-v1.xml
    ${_kagami_tablet_xml})

set(_kagami_protocol_dir "${PROJECT_BINARY_DIR}/wayland-protocols")
set(_kagami_protocol_sources)
foreach(_xml IN LISTS _kagami_wayland_protocols)
    cmake_path(GET _xml STEM _name)
    set(_xml_abs "${_kagami_wp_dir}/${_xml}")
    # Wayland 1.22 (Ubuntu 24.04) rejects the deprecation annotation added in 1.23.
    # Strip only that metadata from a build-tree copy; keep the pinned XML and wire ABI unchanged.
    if(_name STREQUAL "color-management-v1" AND _kagami_scanner_version
       AND _kagami_scanner_version VERSION_LESS "1.23")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_xml_abs}")
        file(READ "${_xml_abs}" _xml_contents)
        string(REGEX REPLACE " deprecated-since=\"[0-9]+\"" "" _xml_contents "${_xml_contents}")
        set(_xml_abs "${_kagami_protocol_dir}/${_name}-compat.xml")
        file(GENERATE OUTPUT "${_xml_abs}" CONTENT "${_xml_contents}")
    endif()
    set(_header "${_kagami_protocol_dir}/${_name}-client-protocol.h")
    set(_code "${_kagami_protocol_dir}/${_name}-protocol.c")
    set(_server_header "${_kagami_protocol_dir}/${_name}-server-protocol.h")
    add_custom_command(
        OUTPUT "${_header}" "${_code}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_kagami_protocol_dir}"
        COMMAND "${_kagami_wayland_scanner}" client-header "${_xml_abs}" "${_header}"
        COMMAND "${_kagami_wayland_scanner}" private-code "${_xml_abs}" "${_code}"
        DEPENDS "${_xml_abs}"
        COMMENT "wayland-scanner: ${_name}"
        VERBATIM)
    list(APPEND _kagami_protocol_sources "${_code}" "${_header}")
    if(KAGAMI_BUILD_TESTS AND _name MATCHES "^(color-management-v1|cursor-shape-v1|xdg-shell|xdg-decoration-unstable-v1|text-input-unstable-v3)$")
        add_custom_command(
            OUTPUT "${_server_header}"
            COMMAND "${_kagami_wayland_scanner}" server-header "${_xml_abs}" "${_server_header}"
            DEPENDS "${_xml_abs}" "${_header}"
            COMMENT "wayland-scanner server header: ${_name}"
            VERBATIM)
        list(APPEND _kagami_protocol_sources "${_server_header}")
    endif()
endforeach()

add_library(kagami_wayland_protocols STATIC ${_kagami_protocol_sources})
target_include_directories(kagami_wayland_protocols SYSTEM PUBLIC "${_kagami_protocol_dir}")
target_link_libraries(kagami_wayland_protocols PUBLIC PkgConfig::KAGAMI_WAYLAND_CLIENT)
set_target_properties(kagami_wayland_protocols PROPERTIES POSITION_INDEPENDENT_CODE ON)

# The Linux entries of the pinned SDL_GameControllerDB, embedded as generated source.
set(_kagami_gamepad_db_cpp "${PROJECT_BINARY_DIR}/generated/gamecontrollerdb_linux.cpp")
add_custom_command(
    OUTPUT "${_kagami_gamepad_db_cpp}"
    COMMAND "${CMAKE_COMMAND}" "-DINPUT=${KAGAMI_GAMECONTROLLERDB}"
            "-DOUTPUT=${_kagami_gamepad_db_cpp}" -DPLATFORM=Linux
            -P "${PROJECT_SOURCE_DIR}/cmake/KagamiEmbedGamepadDb.cmake"
    DEPENDS "${KAGAMI_GAMECONTROLLERDB}" "${PROJECT_SOURCE_DIR}/cmake/KagamiEmbedGamepadDb.cmake"
    COMMENT "Embedding SDL_GameControllerDB (Linux)"
    VERBATIM)

# Links the Linux backends into the platform module.
function(kagami_link_linux_platform target)
    target_sources(${target} PRIVATE "${_kagami_gamepad_db_cpp}")
    # Generated: one long string table; clang-tidy has nothing to check there.
    set_source_files_properties("${_kagami_gamepad_db_cpp}" PROPERTIES SKIP_LINTING ON)
    target_link_libraries(${target} PRIVATE
        kagami_wayland_protocols
        PkgConfig::KAGAMI_WAYLAND_CLIENT
        PkgConfig::KAGAMI_XKBCOMMON
        PkgConfig::KAGAMI_LIBUDEV
        ${CMAKE_DL_LIBS})
    target_include_directories(${target} SYSTEM PRIVATE ${KAGAMI_LIBDECOR_INCLUDE_DIRS}
        ${KAGAMI_PIPEWIRE_INCLUDE_DIRS} ${KAGAMI_ALSA_INCLUDE_DIRS})
endfunction()
