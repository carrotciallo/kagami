# SPDX-License-Identifier: Apache-2.0
# Checks a Mirror-0 MCP smoke run of tests/data/mcp_smoke.jsonl: the process exits 0, requests
# 1-5 each get exactly one successful response, the notification gets none, the capture returns
# an image and the pick hits geometry.
#
# Run mode:   -DAPP=<kagami_mirror0> -DINPUT=<mcp_smoke.jsonl>
# Check mode: -DOUTPUT_FILE=<captured stdout> -DEXIT_CODE=<status> (tests of this script)
cmake_minimum_required(VERSION 3.30)

if(DEFINED APP)
    execute_process(
        COMMAND "${APP}" --offscreen --mcp --validation sync
        INPUT_FILE "${INPUT}"
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err
        RESULT_VARIABLE status)
    # The log reaches the test output, where FAIL_REGULAR_EXPRESSION matches validation messages.
    message("${err}")
else()
    file(READ "${OUTPUT_FILE}" out)
    set(status "${EXIT_CODE}")
endif()

set(failures "")
if(NOT status STREQUAL "0")
    string(APPEND failures "exit status ${status}\n")
endif()
foreach(id RANGE 1 5)
    string(REGEX MATCHALL "\"jsonrpc\":\"2.0\",\"id\":${id}," responses "${out}")
    list(LENGTH responses count)
    if(NOT count EQUAL 1)
        string(APPEND failures "request ${id}: ${count} responses\n")
    endif()
    if(NOT out MATCHES "\"id\":${id},\"result\":")
        string(APPEND failures "request ${id}: no result\n")
    endif()
endforeach()
if(out MATCHES "\"id\":null")
    string(APPEND failures "the notification got a response\n")
endif()
if(out MATCHES "\"isError\":true" OR out MATCHES "\"error\":{")
    string(APPEND failures "an error response\n")
endif()
if(NOT out MATCHES "\"id\":4,\"result\":{\"content\":[^\n]*\"type\":\"image\"")
    string(APPEND failures "view_capture returned no image\n")
endif()
if(NOT out MATCHES "\"id\":5,\"result\":{[^\n]*\"hit\":true")
    string(APPEND failures "view_pick hit nothing\n")
endif()
if(failures)
    message(FATAL_ERROR "MCP smoke failed:\n${failures}")
endif()
message(STATUS "MCP smoke: 5 responses, capture and pick ok")
