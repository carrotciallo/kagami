# SPDX-License-Identifier: Apache-2.0
# Script mode: runs a command that must fail (non-zero exit or abort signal) and whose combined
# output must match the EXPECT regular expression. Used for abort paths such as KAGAMI_ASSERT,
# which ctest alone would report as a crash.
#
#   cmake -DRUN=<exe;args...> -DEXPECT=<regex> -P KagamiExpectFailure.cmake

if(NOT DEFINED RUN OR NOT DEFINED EXPECT)
    message(FATAL_ERROR "KagamiExpectFailure: RUN and EXPECT are required.")
endif()
execute_process(COMMAND ${RUN} RESULT_VARIABLE _result OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(_result EQUAL 0)
    message(FATAL_ERROR "Command succeeded but was expected to fail.\n${_out}${_err}")
endif()
if(NOT "${_out}${_err}" MATCHES "${EXPECT}")
    message(FATAL_ERROR "Output does not match '${EXPECT}':\n${_out}${_err}")
endif()
message(STATUS "Failed as expected (${_result}).")
