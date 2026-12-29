# SPDX-License-Identifier: Apache-2.0
# Packages of games (docs/shipping.md §7), in shipping builds only.

if(KAGAMI_SHIPPING)
    add_custom_target(kagami_packages)
    file(REMOVE_RECURSE "${PROJECT_BINARY_DIR}/vendor")
endif()

# Programs with an adapter for a vendor SDK are for players only together with its runtime, and only
# on request: the terms of each vendor bind whoever hands out the package (docs/shipping.md §8).
option(KAGAMI_PACKAGE_VENDOR_RUNTIMES "Put the runtimes of the vendor SDKs into packages" OFF)

# kagami_vendor_runtime(<name> FILES <file>... LICENSES <file>...)
# Puts the files next to the program of each package, and the texts into licenses/<name>/.
function(kagami_vendor_runtime name)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "" "FILES;LICENSES")
    if(NOT KAGAMI_SHIPPING)
        return()
    endif()
    if(NOT KAGAMI_PACKAGE_VENDOR_RUNTIMES)
        message(FATAL_ERROR "Packages with ${name} contain files of its vendor. Read their terms, "
                            "then set KAGAMI_PACKAGE_VENDOR_RUNTIMES=ON.")
    endif()
    file(COPY ${arg_FILES} DESTINATION "${PROJECT_BINARY_DIR}/vendor")
    file(COPY ${arg_LICENSES} DESTINATION "${PROJECT_BINARY_DIR}/vendor/licenses/${name}")
endfunction()

# For the two functions below: what makes a program one for players. Sets _platform, _program (the
# stripped file), _split (the commands that write it and its debug symbols), _dump and _libraries.
macro(_kagami_release_program program name symbols)
    set(_packages "${PROJECT_BINARY_DIR}/packages")
    set(_work "${PROJECT_BINARY_DIR}/packages/work")
    if(WIN32)
        set(_platform windows)
        # The manifest makes UTF-8 the code page of the program: paths with any character work.
        target_sources(${program} PRIVATE "${PROJECT_SOURCE_DIR}/cmake/utf8.manifest")
        set_target_properties(${program} PROPERTIES WIN32_EXECUTABLE ON)
        target_link_options(${program} PRIVATE /ENTRY:mainCRTStartup)
        set(_program "$<TARGET_FILE:${program}>")
        set(_file "${name}.exe")
        set(_dump "${CMAKE_LINKER};/dump;/dependents")
        set(_libraries advapi32.dll api-ms-win-core-synch-l1-2-0.dll avrt.dll dxgi.dll gdi32.dll imm32.dll
            kernel32.dll ole32.dll shell32.dll user32.dll)
        set(_split COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_PDB_FILE:${program}>"
                   "${_packages}/${symbols}-windows-x86_64.pdb")
    else()
        set(_platform linux)
        set(_program "${_work}/${name}")
        set(_file "${name}")
        set(_dump "${CMAKE_OBJDUMP};-p")
        # As README.txt says (tools/export/package.cpp).
        set(_libraries ld-linux-x86-64.so.2 libc.so.6 libgcc_s.so.1 libm.so.6 libstdc++.so.6
            libudev.so.1 libwayland-client.so.0 libxkbcommon.so.0)
        set(_debug "${_packages}/${symbols}-linux-x86_64.debug")
        set(_split
            COMMAND "${CMAKE_OBJCOPY}" --only-keep-debug "$<TARGET_FILE:${program}>" "${_debug}"
            COMMAND "${CMAKE_OBJCOPY}" --strip-all "--add-gnu-debuglink=${_debug}"
                    "$<TARGET_FILE:${program}>" "${_program}")
    endif()
endmacro()

# _kagami_check_release(<variable> <file>)
# Sets the variable to the command that checks a program for what players must not get.
macro(_kagami_check_release variable file)
    # Lists within a list.
    string(REPLACE ";" "\\;" _check_libraries "${_libraries}")
    string(REPLACE ";" "\\;" _check_dump "${_dump}")
    set(${variable} COMMAND "${CMAKE_COMMAND}" "-DKAGAMI_REQUIRED=${file}"
        "-DKAGAMI_FORBIDDEN=debug_panel\;editor\;solid_view\;tracy\;mcp\;slang\;paths"
        "-DKAGAMI_PATHS=${PROJECT_SOURCE_DIR}\;${PROJECT_BINARY_DIR}"
        "-DKAGAMI_LIBRARIES=${_check_libraries}" "-DKAGAMI_DUMP=${_check_dump}"
        -P "${PROJECT_SOURCE_DIR}/cmake/KagamiCheckStrip.cmake")
endmacro()

# kagami_player_kit(<program>)
# Makes the target kagami_player_kit, a part of kagami_packages, which writes
# build/<preset>/players/<platform>: the program that plays any project, with its shaders and
# notices. The editor makes packages from it (docs/shipping.md §7).
function(kagami_player_kit program)
    _kagami_release_program(${program} ${program} ${program})
    set(_kit "${PROJECT_BINARY_DIR}/players/${_platform}")
    set(_notices "${_work}/PLAYER_NOTICES.txt")
    kagami_write_notices(${_platform} "${_notices}")
    _kagami_check_release(_check "${_kit}/${_file}")
    set(_vendor)
    if(EXISTS "${PROJECT_BINARY_DIR}/vendor")
        set(_vendor COMMAND "${CMAKE_COMMAND}" -E copy_directory "${PROJECT_BINARY_DIR}/vendor" "${_kit}/vendor")
    endif()
    add_custom_target(kagami_player_kit
        COMMAND "${CMAKE_COMMAND}" -E rm -rf "${_kit}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_work}" "${_kit}"
        ${_split}
        COMMAND "${CMAKE_COMMAND}" -E copy "${_program}" "${_kit}/${_file}"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${KAGAMI_SHADER_DIR}" "${_kit}/shaders"
        COMMAND "${CMAKE_COMMAND}" -E copy "${PROJECT_SOURCE_DIR}/LICENSE" "${_kit}/LICENSE"
        COMMAND "${CMAKE_COMMAND}" -E copy "${_notices}" "${_kit}/THIRD_PARTY_NOTICES.txt"
        ${_vendor}
        ${_check}
        DEPENDS ${program} kagami_shaders
        COMMENT "Player for packages of the editor"
        VERBATIM)
    add_dependencies(kagami_packages kagami_player_kit)
endfunction()

# kagami_package_game(<program> GAME <file.game.json> ASSETS <dir> ASSETS_TARGET <target>)
# Makes the target <program>_package, a part of kagami_packages, which writes
# build/<preset>/packages/<name>-<version>-<platform>-x86_64, an archive of it, and next to them the
# debug symbols of the program.
function(kagami_package_game program)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "GAME;ASSETS;ASSETS_TARGET" "")
    set_property(DIRECTORY "${PROJECT_SOURCE_DIR}" APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${arg_GAME}")
    file(READ "${arg_GAME}" _game)
    string(JSON _name GET "${_game}" program)
    string(JSON _version GET "${_game}" version)

    _kagami_release_program(${program} ${_name} "${_name}-${_version}")
    set(_package "${_name}-${_version}-${_platform}-x86_64")
    if(WIN32)
        # A zip file has local times.
        set(_archive "${CMAKE_COMMAND}" -E env TZ=UTC0
                     "${CMAKE_COMMAND}" -E tar cf "${_package}.zip" --format=zip
                     "--mtime=2000-01-01 00:00:00 UTC" "${_package}")
    else()
        # The same files give the same archive, whoever packs them.
        set(_archive tar --create --gzip --sort=name --owner=0 --group=0 --numeric-owner
                     --mtime=2000-01-01T00:00:00Z --mode=u=rwX,go=rX
                     --file "${_package}.tar.gz" "${_package}")
    endif()
    set(_vendor)
    if(EXISTS "${PROJECT_BINARY_DIR}/vendor")
        set(_vendor --vendor "${PROJECT_BINARY_DIR}/vendor")
    endif()
    set(_package "${_packages}/${_package}")
    _kagami_check_release(_check "${_package}/${_file}")
    set(_notices "${_work}/THIRD_PARTY_NOTICES.txt")
    kagami_write_notices(${_platform} "${_notices}")
    add_custom_target(${program}_package
        COMMAND "${CMAKE_COMMAND}" -E rm -rf "${_package}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_work}"
        ${_split}
        COMMAND kagami_export --game "${arg_GAME}" --platform ${_platform} --program "${_program}"
            --assets "${arg_ASSETS}" --shaders "${KAGAMI_SHADER_DIR}"
            --hrtf "${PROJECT_SOURCE_DIR}/assets/audio/fabian.khrtf"
            --license "${PROJECT_SOURCE_DIR}/LICENSE" --notices "${_notices}"
            --asset-licenses "${PROJECT_SOURCE_DIR}/assets/licenses.json" --out "${_package}" ${_vendor}
        ${_check}
        COMMAND "${CMAKE_COMMAND}" -E chdir "${_packages}" ${_archive}
        DEPENDS ${program} ${arg_ASSETS_TARGET} kagami_shaders kagami_export
        COMMENT "Packaging ${_name} ${_version}"
        VERBATIM)
    add_dependencies(kagami_packages ${program}_package)
endfunction()
