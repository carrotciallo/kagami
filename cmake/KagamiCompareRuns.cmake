# SPDX-License-Identifier: Apache-2.0
# Script mode: runs a command several times in separate processes and fails unless every run
# exits 0 and prints identical stdout (determinism gate, Charter §4).
#
#   cmake -DRUN=<exe;args...> [-DRUNS=3] [-DPARALLEL=ON] -P KagamiCompareRuns.cmake

if(NOT DEFINED RUN)
    message(FATAL_ERROR "KagamiCompareRuns: RUN is required.")
endif()
if(NOT RUNS)
    set(RUNS 3)
endif()

# The read-only replay probes never consume stdin. CMake starts all commands in a pipeline
# concurrently; redirect each digest separately and check every exit code, not just the last.
# Recording probes write a common session file and must stay sequential.
if(PARALLEL AND CMAKE_HOST_UNIX)
    string(RANDOM LENGTH 16 _id)
    set(_commands)
    foreach(_run RANGE 1 ${RUNS})
        set(_file_${_run} "${CMAKE_CURRENT_BINARY_DIR}/replay-${_id}-${_run}.out")
        list(APPEND _commands COMMAND sh -c [=[exec "$@" > "$0"]=] "${_file_${_run}}" ${RUN})
    endforeach()
    execute_process(${_commands} RESULTS_VARIABLE _results)
    foreach(_run RANGE 1 ${RUNS})
        file(READ "${_file_${_run}}" _output_${_run})
        file(REMOVE "${_file_${_run}}")
    endforeach()
endif()

set(_reference "")
foreach(_run RANGE 1 ${RUNS})
    if(PARALLEL AND CMAKE_HOST_UNIX)
        math(EXPR _index "${_run} - 1")
        list(GET _results ${_index} _result)
        set(_output "${_output_${_run}}")
    else()
        execute_process(COMMAND ${RUN} RESULT_VARIABLE _result OUTPUT_VARIABLE _output)
    endif()
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR "Run ${_run} failed with exit code ${_result}.")
    endif()
    if(_output STREQUAL "")
        message(FATAL_ERROR "Run ${_run} produced no output.")
    endif()
    if(_run EQUAL 1)
        set(_reference "${_output}")
    elseif(NOT _output STREQUAL _reference)
        message(FATAL_ERROR "Run ${_run} differs:\n  run 1: ${_reference}  run ${_run}: ${_output}")
    endif()
endforeach()
string(STRIP "${_reference}" _reference)
message(STATUS "Identical output across ${RUNS} runs: ${_reference}")
