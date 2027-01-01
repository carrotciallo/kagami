# SPDX-License-Identifier: Apache-2.0
# Patch step of Open Image Denoise 3 (KagamiDependencies.cmake), run in its source directory. The
# extent of the input may change from frame to frame, the kernels skip the weights that pruning
# removed, and the library can be linked statically.
#
# The archive holds the kernels that the patch changes, as devices/vulkan/compile_shaders.py of the
# patched sources writes them to vulkan_shaders.cpp. It needs glslangValidator, which building the
# engine does not.

include("${CMAKE_CURRENT_LIST_DIR}/KagamiPatch.cmake")

kagami_patch_diff("${CMAKE_CURRENT_LIST_DIR}/oidn3-vulkan.patch")

set(_kernels devices/vulkan/vulkan_shaders.cpp)
file(READ ${_kernels} _text)
set(_mark "// With the kernels of Kagami's patch.\n")
string(FIND "${_text}" "${_mark}" _done)
if(_done EQUAL -1)
    if(KAGAMI_PATCH_CHECK)
        message(FATAL_ERROR "${_kernels} is not patched")
    endif()
    file(ARCHIVE_EXTRACT INPUT "${CMAKE_CURRENT_LIST_DIR}/oidn3-vulkan-kernels.tar.xz")
    file(READ kernels.cpp _new)
    file(REMOVE kernels.cpp)
    # Each kernel is `static const uint32_t <name>Code[] = {...};`.
    while(NOT _new STREQUAL "")
        string(FIND "${_new}" "{" _brace)
        string(SUBSTRING "${_new}" 0 ${_brace} _head)
        string(FIND "${_new}" "};\n" _end)
        math(EXPR _end "${_end} + 3")
        string(SUBSTRING "${_new}" 0 ${_end} _kernel)
        string(SUBSTRING "${_new}" ${_end} -1 _new)
        string(FIND "${_text}" "${_head}" _at)
        if(_at EQUAL -1)
            message(FATAL_ERROR "${_kernels} changed: check this patch")
        endif()
        string(SUBSTRING "${_text}" 0 ${_at} _before)
        string(SUBSTRING "${_text}" ${_at} -1 _text)
        string(FIND "${_text}" "};\n" _end)
        math(EXPR _end "${_end} + 3")
        string(SUBSTRING "${_text}" ${_end} -1 _text)
        string(CONCAT _text "${_before}" "${_kernel}" "${_text}")
    endwhile()
    file(WRITE ${_kernels} "${_mark}${_text}")
endif()
