# SPDX-License-Identifier: Apache-2.0
# For the patch steps of dependencies (KagamiDependencies.cmake), run in their source directories.

# Replaces `from` by `to` in `file`, once: a second run finds `to`. With KAGAMI_PATCH_CHECK, a file
# without `to` is an error instead.
function(kagami_patch file from to)
    file(READ "${file}" text)
    string(FIND "${text}" "${to}" done)
    if(NOT done EQUAL -1)
        return()
    endif()
    if(KAGAMI_PATCH_CHECK)
        message(FATAL_ERROR "${file} is not patched")
    endif()
    string(REPLACE "${from}" "${to}" patched "${text}")
    if(patched STREQUAL text)
        message(FATAL_ERROR "${file} changed: check this patch")
    endif()
    file(WRITE "${file}" "${patched}")
endfunction()
