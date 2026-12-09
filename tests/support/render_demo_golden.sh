#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Probe before creating captures. Keep failures, including error.ppm, for inspection.
set -eu
probe=$1
demo=$2
compare=$3
golden=$4
validation=$5
"$probe" --probe-only || exit $?
directory=$(mktemp -d /tmp/kagami-render-demo-golden.XXXXXX)
printf 'Golden capture: %s\n' "$directory"
"$demo" --validation "$validation" --output "$directory/capture"
"$compare" "$golden" "$directory/capture/color.ppm" "$directory/error.ppm"
rm -r -- "$directory"
