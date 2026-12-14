#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Test launcher: runs "$@" against a private headless Weston instance so window tests never
# touch the developer's desktop session. Exits 77 (ctest skip) when Weston is not installed.
# The compositor ignores the user's weston.ini and always runs the desktop shell: a kiosk-shell
# config crashed it on window resize on one host (#79).
#
# Environment:
#   KAGAMI_LIBDECOR_FALLBACK=1  point libdecor at an empty plugin directory so it uses its
#                               built-in fallback plugin instead of loading GTK/Cairo plugins
#                               (used by sanitizer builds: those plugins are uninstrumented).
#   KAGAMI_WESTON_RENDERER      Weston renderer, default "pixman"; Vulkan swapchain tests use
#                               "gl" (RADV's Wayland WSI stalls on the pixman renderer).
set -eu

if ! command -v weston >/dev/null 2>&1; then
    echo "headless_wayland: weston not found; skipping" >&2
    exit 77
fi

runtime=$(mktemp -d "${TMPDIR:-/tmp}/kagami-wayland-XXXXXX")
weston_pid=""

cleanup() {
    if [ -n "$weston_pid" ]; then
        kill "$weston_pid" 2>/dev/null || true
        wait "$weston_pid" 2>/dev/null || true
    fi
    case "$runtime" in
    */kagami-wayland-??????) rm -rf -- "$runtime" ;;
    esac
}
trap cleanup EXIT INT TERM

chmod 700 "$runtime"
socket=kagami-test
XDG_RUNTIME_DIR="$runtime" weston --backend=headless --renderer="${KAGAMI_WESTON_RENDERER:-pixman}" --socket="$socket" \
    --no-config --shell=desktop \
    --idle-time=0 ${KAGAMI_WESTON_REFRESH_MHZ:+--refresh-rate="$KAGAMI_WESTON_REFRESH_MHZ"} --log="$runtime/weston.log" &
weston_pid=$!

# Bounded wait for the compositor socket: 100 x 0.1 s.
attempt=0
while [ ! -S "$runtime/$socket" ]; do
    attempt=$((attempt + 1))
    if [ "$attempt" -gt 100 ] || ! kill -0 "$weston_pid" 2>/dev/null; then
        echo "headless_wayland: weston did not come up; log follows" >&2
        cat "$runtime/weston.log" >&2 2>/dev/null || true
        exit 1
    fi
    sleep 0.1
done

if [ "${KAGAMI_LIBDECOR_FALLBACK:-0}" = 1 ]; then
    mkdir "$runtime/libdecor-plugins"
    LIBDECOR_PLUGIN_DIR="$runtime/libdecor-plugins"
    export LIBDECOR_PLUGIN_DIR
fi

# Do not let GTK decorations wait for desktop portals on the host session bus. A private,
# nonexistent socket fails immediately without disabling the real libdecor plugins.
export DBUS_SESSION_BUS_ADDRESS="unix:path=$runtime/bus"

status=0
env -u DISPLAY XDG_RUNTIME_DIR="$runtime" WAYLAND_DISPLAY="$socket" "$@" || status=$?
exit "$status"
