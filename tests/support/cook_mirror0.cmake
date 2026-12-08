# SPDX-License-Identifier: Apache-2.0
execute_process(COMMAND "${PROBE}" --probe-only RESULT_VARIABLE _probe)
if(_probe STREQUAL "77")
    message(STATUS "Mirror-0 cook skipped: no usable GPU")
    return()
endif()
if(NOT _probe STREQUAL "0")
    message(FATAL_ERROR "Mirror-0 GPU probe failed: ${_probe}")
endif()
execute_process(COMMAND "${COOKER}" --source "${SOURCE}" --out "${OUT}" --search-path "${SEARCH}"
    COMMAND_ERROR_IS_FATAL ANY)
