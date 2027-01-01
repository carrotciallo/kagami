# SPDX-License-Identifier: Apache-2.0
# Checks assets/licenses.json (docs/shipping.md §8): every file under assets/ has exactly one entry
# with a permitted license, no entry is left over, and assets/LICENSES.md says the same. With
# -DWRITE=ON it writes that file instead. Script mode:
#
#   cmake -DKAGAMI_ROOT=<repo root> [-DWRITE=ON] -P cmake/KagamiAssetLicenses.cmake

cmake_minimum_required(VERSION 3.30)

file(REAL_PATH "${KAGAMI_ROOT}/assets" _assets)
file(READ "${_assets}/licenses.json" _json)

file(GLOB_RECURSE _files RELATIVE "${_assets}" "${_assets}/*")
list(REMOVE_ITEM _files LICENSES.md licenses.json)
set(_unmatched ${_files})
set(_errors "")
set(_texts "")

set(_table "# Asset sources and licenses

Generated from `licenses.json` by `cmake -DKAGAMI_ROOT=. -DWRITE=ON -P cmake/KagamiAssetLicenses.cmake`.

Source-format sample content (AGENTS.md §3.1). Cooked output goes to `build/`. The files of
`kagami_sample_models/` are too large to commit: `cmake/KagamiDependencies.cmake` fetches them by
SHA-256 into `build/<preset>/_deps/`, and `kagami_cook --search-path` finds them there. Those of
`kagami_bistro/` are only for `kagami_bench`: its `kagami_bench_bistro` target fetches them
into `build/<preset>/bench/` (`docs/bench.md` §1).

| Asset | Files | Author | Source | License | Changes |
| --- | --- | --- | --- | --- | --- |
")

string(JSON _count LENGTH "${_json}" assets)
math(EXPR _last "${_count} - 1")
foreach(_i RANGE ${_last})
    foreach(_key IN ITEMS title author source license)
        string(JSON _${_key} ERROR_VARIABLE _missing GET "${_json}" assets ${_i} ${_key})
        if(_missing OR _${_key} STREQUAL "")
            string(APPEND _errors "\n  entry ${_i} has no ${_key}")
        endif()
    endforeach()
    foreach(_key IN ITEMS changes text)
        string(JSON _${_key} ERROR_VARIABLE _missing GET "${_json}" assets ${_i} ${_key})
        if(_missing)
            set(_${_key} "")
        endif()
    endforeach()
    string(JSON _url ERROR_VARIABLE _missing GET "${_json}" licenses "${_license}")
    if(_missing)
        string(APPEND _errors "\n  ${_title}: license '${_license}' is not permitted")
    endif()
    if(_text)
        list(APPEND _texts "${_text}")
    endif()

    set(_cell "")
    string(JSON _path_count LENGTH "${_json}" assets ${_i} paths)
    math(EXPR _last_path "${_path_count} - 1")
    foreach(_p RANGE ${_last_path})
        string(JSON _path GET "${_json}" assets ${_i} paths ${_p})
        string(APPEND _cell "`${_path}`<br>")
        if(_path MATCHES "^kagami_(sample_models|bistro)/")
            continue()
        endif()
        string(REPLACE "." "\\." _regex "${_path}")
        string(REPLACE "*" ".*" _regex "${_regex}")
        set(_matching ${_files})
        list(FILTER _matching INCLUDE REGEX "^${_regex}$")
        if(NOT _matching)
            string(APPEND _errors "\n  ${_title}: no file is '${_path}'")
        endif()
        foreach(_file IN LISTS _matching)
            if(NOT _file IN_LIST _unmatched)
                string(APPEND _errors "\n  ${_file} has more than one entry")
            endif()
            list(REMOVE_ITEM _unmatched "${_file}")
        endforeach()
    endforeach()
    string(REGEX REPLACE "<br>$" "" _cell "${_cell}")
    string(APPEND _table
        "| ${_title} | ${_cell} | ${_author} | ${_source} | [${_license}](${_url}) | ${_changes} |\n")
endforeach()

if(_texts)
    list(REMOVE_ITEM _unmatched ${_texts})
endif()
foreach(_file IN LISTS _unmatched)
    string(APPEND _errors "\n  ${_file} has no entry")
endforeach()
if(_errors)
    message(FATAL_ERROR "assets/licenses.json:${_errors}")
endif()

if(WRITE)
    file(WRITE "${_assets}/LICENSES.md" "${_table}")
    return()
endif()
file(READ "${_assets}/LICENSES.md" _present)
string(REPLACE "\r\n" "\n" _present "${_present}")
if(NOT _present STREQUAL _table)
    message(FATAL_ERROR "assets/LICENSES.md is not what assets/licenses.json gives (see its header)")
endif()
