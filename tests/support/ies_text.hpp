// SPDX-License-Identifier: Apache-2.0
#pragma once
// Synthetic IESNA LM-63 files for the IES cooker and renderer tests (docs/rendering.md §3.5).

#include <cmath>
#include <format>
#include <functional>
#include <string>
#include <vector>

namespace kagami::test {

using Candela = std::function<double(double theta, double phi)>; // Degrees.

/// An LM-63-2019 file sampling `candela` on the given angle tables.
[[nodiscard]] inline std::string iesFile(const std::vector<double>& vertical,
                                         const std::vector<double>& horizontal,
                                         const Candela& candela, double multiplier = 1.0) {
    std::string text = "IESNA:LM-63-2019\n[TEST] kagami\n[MANUFAC] none\nTILT=NONE\n";
    text += std::format("1 -1 {} {} {} 1 2 0 0 0\n1.0 1 100\n", multiplier, vertical.size(),
                        horizontal.size());
    for (const double v : vertical) {
        text += std::format("{} ", v);
    }
    text += '\n';
    for (const double h : horizontal) {
        text += std::format("{} ", h);
    }
    text += '\n';
    for (const double h : horizontal) {
        for (const double v : vertical) {
            text += std::format("{:.6f} ", candela(v, h) / multiplier);
        }
        text += '\n';
    }
    return text;
}

[[nodiscard]] inline std::vector<double> range(double first, double last, double step) {
    std::vector<double> out;
    const auto steps = static_cast<int>(std::lround((last - first) / step));
    for (int i = 0; i <= steps; ++i) {
        out.push_back(first + (i * step));
    }
    return out;
}

} // namespace kagami::test
