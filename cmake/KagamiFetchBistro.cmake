# SPDX-License-Identifier: Apache-2.0
# Downloads the source content of the benchmark (docs/bench.md §1) into DIR, unless it is there:
#
#   cmake -DDIR=<directory> -P cmake/KagamiFetchBistro.cmake
#
# 1.6 GB, so only the kagami_bench_bistro target asks for it. assets/licenses.json has its license.

cmake_minimum_required(VERSION 3.30)

set(_name kagami-bistro-1)
# The parts of the archive, in order. A download that breaks off starts again at its part.
set(_parts
    088d143a43d8524a5941bbfc4e84eb0b7c338ef63a18db5c10418dc0aa21dd01
    9136194a3e03c0e2f9ba2890c541ffa581c01eaee8c3dbb6b247daa84543b061
    7c8a6fb2a003553f0fcb7eea15afc740ea77c417f43e12953fa2b0411643c8a7
    5a206ea9298333c6718164a4e66e616120f2a2be9ed60939fe6211b0195c6641
    b863395e6834b52d2c47d7cbad6250174c49659f462402ee362bb6499f5b6909
    2bfb20a43cec8c16bffb6a0e06b30fd982b6d8b2c2d1dbccc840772e5e3d9c09
    d14b2da3c7d5c5fd387ef288f54e3ee37d1ab625ae9bbcab183c50a34b5d3540
    d3414797788673a6aad8c56609ca8ac3963135ae5742db6b76c4f1a769b05c58)
if(EXISTS "${DIR}/${_name}.done")
    return()
endif()
set(_files "")
foreach(_sha256 IN LISTS _parts)
    list(LENGTH _files _i)
    set(_file "${DIR}/${_name}.tar.zst.${_i}")
    message(STATUS "Downloading ${_name}, part ${_i} of 0 to 7 (1.6 GB in all)")
    file(DOWNLOAD
        "https://github.com/carrotciallo/kagami/releases/download/content-bistro-1/${_name}.tar.zst.${_i}"
        "${_file}" EXPECTED_HASH SHA256=${_sha256} SHOW_PROGRESS)
    list(APPEND _files "${_file}")
endforeach()
set(_archive "${DIR}/${_name}.tar.zst")
execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${_files}
    OUTPUT_FILE "${_archive}" COMMAND_ERROR_IS_FATAL ANY)
file(ARCHIVE_EXTRACT INPUT "${_archive}" DESTINATION "${DIR}")
file(REMOVE "${_archive}" ${_files})
file(TOUCH "${DIR}/${_name}.done")
