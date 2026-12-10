// SPDX-License-Identifier: Apache-2.0
// Entry point for the headless RHI GPU test suite: probes for a Charter-profile device before
// running doctest (exiting 77 to skip when no capable device is present).

#include "gpu_test_support.hpp"

#include <cstddef>
#include <span>
#include <string_view>

#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

int main(int argc, const char* const* argv) {
    if (const int probe = kagami::test::probeDevice(false); probe != 0) {
        return probe;
    }
    const std::span<const char* const> args(argv, static_cast<std::size_t>(argc));
    if (args.size() > 1 && std::string_view(args[1]) == "--probe-only") {
        return 0;
    }
    doctest::Context context(argc, argv);
    return context.run();
}
