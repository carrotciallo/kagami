# SPDX-License-Identifier: Apache-2.0
# For the patch steps of dependencies (KagamiDependencies.cmake), run in their source directories.

# Replaces `from` by `to` in `file`, once: a second run finds `to`.
function(kagami_patch file from to)
    file(READ "${file}" text)
    string(FIND "${text}" "${to}" done)
    if(NOT done EQUAL -1)
        return()
    endif()
    string(REPLACE "${from}" "${to}" patched "${text}")
    if(patched STREQUAL text)
        message(FATAL_ERROR "${file} changed: check this patch")
    endif()
    file(WRITE "${file}" "${patched}")
endfunction()
