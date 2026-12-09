// SPDX-License-Identifier: Apache-2.0
#include "cook_ies.hpp"

#include "cook_texture.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <format>
#include <memory>
#include <numbers>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::cooker {
namespace {

using runtime::cooked::kLightProfileHeight;
using runtime::cooked::kLightProfileWidth;

/// Upper bound on either angle count; real files stay far below it.
constexpr std::size_t kMaxAngles = 4096;

/// Horizontal symmetry, from the first and last horizontal angle (LM-63 type C).
enum class Symmetry : std::uint8_t {
    Rotational, ///< One horizontal angle (0).
    Quadrant,   ///< 0-90: symmetric about the 0-180 and 90-270 planes.
    Bilateral,  ///< 0-180: symmetric about the 0-180 plane.
    Lateral,    ///< 90-270: symmetric about the 90-270 plane.
    Full,       ///< 0-360.
};

struct Photometry {
    std::vector<double> vertical;   ///< Degrees, strictly increasing.
    std::vector<double> horizontal; ///< Degrees, strictly increasing.
    std::vector<double> candela;    ///< By horizontal angle, then vertical angle.
    Symmetry symmetry = Symmetry::Full;
};

[[nodiscard]] Error malformed(std::string message) {
    return Error{.code = ErrorCode::InvalidArgument, .message = "IES: " + std::move(message)};
}

[[nodiscard]] std::string_view trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

/// The numbers after the TILT line, split on whitespace and commas.
[[nodiscard]] Result<std::vector<double>> numbersAfterTilt(std::string_view text) {
    std::size_t offset = 0;
    while (true) {
        if (offset >= text.size()) {
            return std::unexpected(malformed("missing TILT line"));
        }
        const std::size_t end = std::min(text.find('\n', offset), text.size());
        const std::string_view line = trim(text.substr(offset, end - offset));
        offset = end + 1;
        if (!line.starts_with("TILT=")) {
            continue; // Format line, keywords and free-form labels.
        }
        if (trim(line.substr(5)) != "NONE") {
            return makeError(ErrorCode::Unsupported, "IES: only TILT=NONE is supported");
        }
        break;
    }
    constexpr std::string_view kSeparators = " \t\r\n,";
    std::vector<double> numbers;
    while (true) {
        const std::size_t start = text.find_first_not_of(kSeparators, offset);
        if (start == std::string_view::npos) {
            break;
        }
        offset = std::min(text.find_first_of(kSeparators, start), text.size());
        const std::string_view token = text.substr(start, offset - start);
        const char* last = std::to_address(token.end());
        double value = 0.0;
        const auto [end, error] = std::from_chars(std::to_address(token.begin()), last, value);
        if (error != std::errc{} || end != last || !std::isfinite(value)) {
            return std::unexpected(malformed(std::format("malformed number '{}'", token)));
        }
        numbers.push_back(value);
    }
    return numbers;
}

[[nodiscard]] bool increasing(const std::vector<double>& angles) {
    return std::ranges::adjacent_find(angles, std::greater_equal{}) == angles.end();
}

[[nodiscard]] Result<Symmetry> symmetryOf(const std::vector<double>& horizontal) {
    const double first = horizontal.front();
    const double last = horizontal.back();
    if (horizontal.size() == 1 && first == 0.0) {
        return Symmetry::Rotational;
    }
    if (first == 0.0 && last == 90.0) {
        return Symmetry::Quadrant;
    }
    if (first == 0.0 && last == 180.0) {
        return Symmetry::Bilateral;
    }
    if (first == 90.0 && last == 270.0) {
        return Symmetry::Lateral;
    }
    if (first == 0.0 && last == 360.0) {
        return Symmetry::Full;
    }
    return std::unexpected(
        malformed(std::format("unsupported horizontal angle range {}-{}", first, last)));
}

[[nodiscard]] Result<Photometry> parse(std::string_view text) {
    auto numbers = numbersAfterTilt(text);
    if (!numbers) {
        return std::unexpected(numbers.error());
    }
    const std::vector<double>& n = *numbers;
    constexpr std::size_t kHeader = 13; // Lamp, ballast and geometry fields before the angles.
    if (n.size() < kHeader) {
        return std::unexpected(malformed("truncated header"));
    }
    const double multiplier = n[2];
    const double verticalCount = n[3];
    const double horizontalCount = n[4];
    const double photometricType = n[5];
    const double ballastFactor = n[10];
    const auto validCount = [](double count, double minimum) {
        return count >= minimum && count <= static_cast<double>(kMaxAngles) &&
               count == std::floor(count);
    };
    if (!validCount(verticalCount, 2.0) || !validCount(horizontalCount, 1.0)) {
        return std::unexpected(malformed("invalid angle counts"));
    }
    if (photometricType != 1.0) {
        return makeError(ErrorCode::Unsupported, "IES: only type C photometry is supported");
    }
    if (!(multiplier > 0.0) || !(ballastFactor > 0.0)) {
        return std::unexpected(malformed("candela multiplier and ballast factor must be positive"));
    }
    const auto nv = static_cast<std::size_t>(verticalCount);
    const auto nh = static_cast<std::size_t>(horizontalCount);
    const std::size_t expected = kHeader + nv + nh + (nv * nh);
    if (n.size() != expected) {
        return std::unexpected(
            malformed(std::format("expected {} values, found {}", expected, n.size())));
    }
    Photometry out;
    const auto at = n.begin() + kHeader;
    out.vertical.assign(at, at + static_cast<std::ptrdiff_t>(nv));
    out.horizontal.assign(at + static_cast<std::ptrdiff_t>(nv),
                          at + static_cast<std::ptrdiff_t>(nv + nh));
    out.candela.assign(at + static_cast<std::ptrdiff_t>(nv + nh), n.end());
    if (!increasing(out.vertical) || !increasing(out.horizontal)) {
        return std::unexpected(malformed("angle tables must be strictly increasing"));
    }
    const double v0 = out.vertical.front();
    const double v1 = out.vertical.back();
    if ((v0 != 0.0 && v0 != 90.0) || (v1 != 90.0 && v1 != 180.0)) {
        return std::unexpected(
            malformed(std::format("unsupported vertical angle range {}-{}", v0, v1)));
    }
    auto symmetry = symmetryOf(out.horizontal);
    if (!symmetry) {
        return std::unexpected(symmetry.error());
    }
    out.symmetry = *symmetry;
    if (std::ranges::any_of(out.candela, [](double c) { return c < 0.0; })) {
        return std::unexpected(malformed("negative candela value"));
    }
    for (double& c : out.candela) {
        c *= multiplier * ballastFactor;
    }
    return out;
}

/// Folds `phi` (degrees, [0, 360)) into the horizontal table's range.
[[nodiscard]] double foldPhi(Symmetry symmetry, double phi) {
    switch (symmetry) {
    case Symmetry::Rotational:
        return 0.0;
    case Symmetry::Quadrant: {
        const double half = phi > 180.0 ? 360.0 - phi : phi;
        return half > 90.0 ? 180.0 - half : half;
    }
    case Symmetry::Bilateral:
        return phi > 180.0 ? 360.0 - phi : phi;
    case Symmetry::Lateral:
        if (phi < 90.0) {
            return 180.0 - phi;
        }
        return phi > 270.0 ? 540.0 - phi : phi;
    case Symmetry::Full:
        return phi;
    }
    return phi;
}

/// Lower index and weight of the upper neighbor for linear interpolation in `angles`.
[[nodiscard]] std::pair<std::size_t, double> bracket(const std::vector<double>& angles,
                                                     double angle) {
    if (angles.size() == 1) {
        return {0, 0.0};
    }
    const auto upper = std::ranges::upper_bound(angles, angle);
    const auto i = static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(
        upper - angles.begin() - 1, 0, static_cast<std::ptrdiff_t>(angles.size()) - 2));
    const double t = (angle - angles[i]) / (angles[i + 1] - angles[i]);
    return {i, std::clamp(t, 0.0, 1.0)};
}

/// Bilinear candela at (theta, phi) in degrees; zero outside the vertical table.
[[nodiscard]] double candelaAt(const Photometry& p, double theta, double phi) {
    if (theta < p.vertical.front() || theta > p.vertical.back()) {
        return 0.0;
    }
    const std::size_t nv = p.vertical.size();
    const auto [v, tv] = bracket(p.vertical, theta);
    const auto [h, th] = bracket(p.horizontal, foldPhi(p.symmetry, phi));
    const std::size_t h1 = std::min(h + 1, p.horizontal.size() - 1);
    const auto column = [&](std::size_t c) {
        return std::lerp(p.candela[(c * nv) + v], p.candela[(c * nv) + v + 1], tv);
    };
    return std::lerp(column(h), column(h1), th);
}

} // namespace

Result<runtime::CookedLightProfile> cookIes(std::span<const std::byte> bytes) {
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), // NOLINT: ASCII text
                                bytes.size());
    auto photometry = parse(text);
    if (!photometry) {
        return std::unexpected(photometry.error());
    }
    const double peak = std::ranges::max(photometry->candela);
    if (!(peak > 0.0)) {
        return std::unexpected(malformed("all candela values are zero"));
    }
    runtime::CookedLightProfile out{.peakCandela = static_cast<float>(peak)};
    out.texels.resize(std::size_t{kLightProfileWidth} * kLightProfileHeight * 2);
    const double dTheta = 180.0 / kLightProfileHeight;
    const double dPhi = 360.0 / kLightProfileWidth;
    constexpr double kDegree = std::numbers::pi / 180.0;
    double solidAngle = 0.0;
    for (std::uint32_t row = 0; row < kLightProfileHeight; ++row) {
        const double theta = (row + 0.5) * dTheta;
        const double band =
            (std::cos(row * dTheta * kDegree) - std::cos((row + 1) * dTheta * kDegree)) * dPhi *
            kDegree;
        for (std::uint32_t column = 0; column < kLightProfileWidth; ++column) {
            const double value = candelaAt(*photometry, theta, (column + 0.5) * dPhi) / peak;
            solidAngle += value * band;
            const std::uint16_t half = toHalf(static_cast<float>(value));
            const std::size_t texel = (std::size_t{row} * kLightProfileWidth) + column;
            out.texels[2 * texel] = static_cast<std::byte>(half & 0xFFU);
            out.texels[(2 * texel) + 1] = static_cast<std::byte>(half >> 8U);
        }
    }
    out.solidAngle = static_cast<float>(solidAngle);
    return out;
}

} // namespace kagami::cooker
