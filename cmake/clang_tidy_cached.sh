#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Runs clang-tidy unless the same input has passed before (KAGAMI_CLANG_TIDY_CACHE).
# usage: clang_tidy_cached.sh CACHE_DIR CLANG_TIDY [OPTION...] SOURCE -- COMPILER [ARGUMENT...]
#
# The input is this script, the version of clang-tidy, both command lines, the .clang-tidy files
# above the source, and every file that the source includes, byte for byte: comments count, as
# they hold NOLINT. Only a pass is kept, as an empty file named after the hash of its input.
cache=$1
shift

# Prints every part of the input, or fails. The subshell keeps the arguments of the script.
describe() (
    sha256sum "$0" && "$1" --version || exit
    printf '%s\n' "$@"
    while [ "$1" != -- ]; do
        source=$1
        shift
    done
    shift
    dir=$source
    while [ "$dir" != / ]; do
        dir=$(dirname "$dir")
        if [ -f "$dir/.clang-tidy" ]; then
            sha256sum "$dir/.clang-tidy" || exit
        fi
    done
    # The compile command without its outputs lists the files.
    count=$#
    while [ "$count" -gt 0 ]; do
        case $1 in
            -o | -MF | -MT | -MQ) shift; count=$((count - 1)) ;;
            -c | -MD | -MMD) ;;
            *) set -- "$@" "$1" ;;
        esac
        shift
        count=$((count - 1))
    done
    files=$("$@" -M -MT input) || exit
    printf '%s\n' "${files#input:}" | sed 's/\\$//' | xargs sha256sum
)

entry=
if input=$(describe "$@" 2>/dev/null); then
    entry=$cache/$(printf '%s\n' "$input" | sha256sum | cut -d ' ' -f 1)
    if [ -f "$entry" ]; then
        touch "$entry" # Unused entries are removed by age.
        exit 0
    fi
fi
"$@" || exit
[ -z "$entry" ] || { mkdir -p "$cache" && : > "$entry"; }
