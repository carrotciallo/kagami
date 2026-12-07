# SPDX-License-Identifier: Apache-2.0
# Script mode: runs a command several times in separate processes and fails unless every run
# exits 0 and prints identical stdout (determinism gate, Charter §4).
#
#   cmake -DRUN=<exe;args...> [-DRUNS=3] -P KagamiCompareRuns.cmake

if(NOT DEFINED RUN)
    message(FATAL_ERROR "KagamiCompareRuns: RUN is required.")
endif()
if(NOT RUNS)
    set(RUNS 3)
endif()

set(_reference "")
foreach(_run RANGE 1 ${RUNS})
    execute_process(COMMAND ${RUN} RESULT_VARIABLE _result OUTPUT_VARIABLE _output)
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
