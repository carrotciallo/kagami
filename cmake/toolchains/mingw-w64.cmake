# SPDX-License-Identifier: Apache-2.0
# Cross toolchain: Linux host -> x86_64 Windows via MinGW-w64 GCC. Used by the `mingw-cross`
# preset to exercise the Win32 code paths under Wine; it does not replace the MSVC build.

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(_kagami_mingw_triple x86_64-w64-mingw32)
set(CMAKE_C_COMPILER ${_kagami_mingw_triple}-gcc)
set(CMAKE_CXX_COMPILER ${_kagami_mingw_triple}-g++)
set(CMAKE_RC_COMPILER ${_kagami_mingw_triple}-windres)

set(CMAKE_FIND_ROOT_PATH /usr/${_kagami_mingw_triple})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
# Host packages (the pinned Slang compiler) must remain findable.
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)

# Self-contained executables: no libstdc++/libgcc/winpthread DLLs to stage for Wine.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")
