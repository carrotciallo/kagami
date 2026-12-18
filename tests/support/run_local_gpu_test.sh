#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Run local GPU tests as the caller, optionally reclaiming kernel caches after they exit.

usage() {
    echo 'Usage: run_local_gpu_test.sh [--reclaim-kernel-caches] -- command [arguments...]'
}

reclaim=0
case "${1:-}" in
    --help|-h) usage; exit 0 ;;
    --reclaim-kernel-caches) reclaim=1; shift ;;
esac
if [ "${1:-}" != -- ] || [ "$#" -lt 2 ]; then
    usage >&2
    exit 2
fi
shift

if [ "$reclaim" -eq 0 ]; then
    exec "$@"
fi
if [ "$(uname -s)" != Linux ]; then
    echo 'Kernel cache reclaim is supported only on Linux.' >&2
    exit 2
fi

test_status=0
"$@" || test_status=$?
# The foreground test process has returned, including its normal Vulkan teardown.
if ! sudo -n -- sysctl -q -w vm.drop_caches=2; then
    echo 'GPU test exited, but kernel cache reclaim failed. Authorize sudo in your terminal and run sudo sysctl -w vm.drop_caches=2 if needed.' >&2
    if [ "$test_status" -eq 0 ]; then
        exit 1
    fi
fi
exit "$test_status"
