// SPDX-License-Identifier: Apache-2.0
// Entry point for the headless RHI GPU test suite: probes for a Charter-profile device before
// running doctest (exiting 77 to skip when no capable device is present).

#include "gpu_test_support.hpp"

#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

int main(int argc, const char* const* argv) {
    if (const int probe = kagami::test::probeDevice(false); probe != 0) {
        return probe;
    }
    doctest::Context context(argc, argv);
    return context.run();
}
