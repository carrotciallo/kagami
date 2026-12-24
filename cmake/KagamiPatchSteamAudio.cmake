# SPDX-License-Identifier: Apache-2.0
# Patch step of Steam Audio (KagamiDependencies.cmake), run in its source directory.

include("${CMAKE_CURRENT_LIST_DIR}/KagamiPatch.cmake")

# The branch of multiplyAccumulate for unaligned data loads the sum as aligned, which faults when
# IPP does not replace it.
kagami_patch(core/src/core/array_math.cpp
    "float4::load(&outData[i]));\n\n            float4::storeu("
    "float4::loadu(&outData[i]));\n\n            float4::storeu(")
# MinGW: GCC has the operators that MSVC lacks, and file names are case-sensitive on the host.
kagami_patch(core/src/core/float4.h
    "#if defined(IPL_OS_WINDOWS)\n\nnamespace ipl {\n\ninline float4_t operator+"
    "#if defined(IPL_COMPILER_MSVC)\n\nnamespace ipl {\n\ninline float4_t operator+")
kagami_patch(core/src/core/log.cpp "#include <Windows.h>" "#include <windows.h>")
