// SPDX-License-Identifier: Apache-2.0
// Independently derived from Andersson et al., "FLIP: A Difference Evaluator for Alternating
// Images", 2020, doi:10.1145/3406183, sections 4.1–4.3. No NVIDIA implementation code is used.
#include "ldr_flip.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numbers>
#include <numeric>
#include <type_traits>
#include <utility>

namespace kagami::test::ldr_flip {
namespace {

constexpr double kPpd = 67.0;
constexpr double kPiSquared = std::numbers::pi * std::numbers::pi;
constexpr int kColorRadius = 10;  // ceil(3 * sqrt(0.04 / (2*pi^2)) * 67), eq. 6.
constexpr int kFeatureRadius = 9; // ceil(3 * 0.5 * 0.082 * 67), section 4.2.1.
using Color = std::array<double, 3>;
using Plane = std::vector<double>;
using Planes = std::array<Plane, 3>;

Color xyz(const Color& rgb) {
    return {(0.4124564 * rgb[0]) + (0.3575761 * rgb[1]) + (0.1804375 * rgb[2]),
            (0.2126729 * rgb[0]) + (0.7151522 * rgb[1]) + (0.0721750 * rgb[2]),
            (0.0193339 * rgb[0]) + (0.1191920 * rgb[1]) + (0.9503041 * rgb[2])};
}

Color huntLab(const Color& rgb) {
    const auto tristimulus = xyz(rgb);
    const auto f = [](double value) {
        constexpr double kDelta = 6.0 / 29.0;
        return value > kDelta * kDelta * kDelta ? std::cbrt(value)
                                                : (value / (3.0 * kDelta * kDelta)) + (4.0 / 29.0);
    };
    const double x = f(tristimulus[0] / 0.95047);
    const double y = f(tristimulus[1]);
    const double z = f(tristimulus[2] / 1.08883);
    const double lightness = (116.0 * y) - 16.0;
    return {lightness, 5.0 * lightness * (x - y), 2.0 * lightness * (y - z)}; // Eq. 7.
}

double hyab(const Color& a, const Color& b) {
    return std::abs(a[0] - b[0]) + std::hypot(a[1] - b[1], a[2] - b[2]); // Eq. 8.
}

Color opponentToRgb(const Color& opponent) {
    const double y = opponent[0];
    const double x = (opponent[1] + y) * 0.95047;
    const double z = (y - opponent[2]) * 1.08883;
    return {std::clamp(3.2404542 * x - 1.5371385 * y - 0.4985314 * z, 0.0, 1.0),
            std::clamp(-0.9692660 * x + 1.8760108 * y + 0.0415560 * z, 0.0, 1.0),
            std::clamp(0.0556434 * x - 0.2040259 * y + 1.0572252 * z, 0.0, 1.0)};
}

double linearize(double value, Encoding encoding) {
    switch (encoding) {
    case Encoding::Linear:
        return value;
    case Encoding::Srgb:
        return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
    }
    std::unreachable();
}

Result<Planes> opponentPlanes(const Image& image, std::size_t count) {
    return std::visit(
        [&](auto samples) -> Result<Planes> {
            if (samples.size() != count * 3) {
                return makeError(ErrorCode::InvalidArgument, "FLIP: expected tightly packed RGB");
            }
            Planes planes{Plane(count), Plane(count), Plane(count)};
            for (std::size_t i = 0; i < count; ++i) {
                Color rgb{};
                for (std::size_t c = 0; c < 3; ++c) {
                    constexpr bool kBytes = std::is_same_v<typename decltype(samples)::element_type,
                                                           const std::uint8_t>;
                    const double value =
                        static_cast<double>(samples[(i * 3) + c]) / (kBytes ? 255.0 : 1.0);
                    if constexpr (!kBytes) {
                        if (!std::isfinite(value) || value < 0.0 || value > 1.0) {
                            return makeError(ErrorCode::InvalidArgument,
                                             "FLIP: float RGB must be finite and in [0, 1]");
                        }
                    }
                    rgb[c] = linearize(value, image.encoding);
                }
                const Color tristimulus = xyz(rgb);
                // Affine-normalized Yy/cx/cz. Channel-wise linear filtering commutes with the
                // omitted Lab scale/offsets; Y is already the normalized feature luminance.
                planes[0][i] = tristimulus[1];
                planes[1][i] = (tristimulus[0] / 0.95047) - tristimulus[1];
                planes[2][i] = tristimulus[1] - (tristimulus[2] / 1.08883);
            }
            return planes;
        },
        image.pixels);
}

// Clamp indices once per axis rather than doing border checks inside every convolution tap.
std::vector<std::size_t> borderIndices(std::uint32_t size, int radius) {
    const auto taps = (2 * static_cast<std::size_t>(radius)) + 1;
    std::vector<std::size_t> indices(static_cast<std::size_t>(size) * taps);
    for (std::size_t i = 0; i < size; ++i) {
        for (int tap = -radius; tap <= radius; ++tap) {
            const auto position = std::clamp(static_cast<std::int64_t>(i) + tap, std::int64_t{0},
                                             static_cast<std::int64_t>(size) - 1);
            indices[(i * taps) + static_cast<std::size_t>(tap + radius)] =
                static_cast<std::size_t>(position);
        }
    }
    return indices;
}

struct Convolution {
    std::size_t width;
    std::size_t height;
    std::vector<std::size_t> x;
    std::vector<std::size_t> y;
    Plane scratch;

    Convolution(std::uint32_t w, std::uint32_t h, int radius)
        : width(w), height(h), x(borderIndices(w, radius)), y(borderIndices(h, radius)),
          scratch(width * height) {}

    void apply(std::span<const double> input, Plane& output, std::span<const double> horizontal,
               std::span<const double> vertical) {
        KAGAMI_ASSERT(input.size() == scratch.size() && output.size() == scratch.size(),
                      "convolution plane sizes");
        KAGAMI_ASSERT(horizontal.size() == x.size() / width && vertical.size() == y.size() / height,
                      "convolution kernel sizes");
        const std::size_t taps = horizontal.size();
        for (std::size_t row = 0; row < height; ++row) {
            for (std::size_t column = 0; column < width; ++column) {
                double sum = 0.0;
                for (std::size_t tap = 0; tap < taps; ++tap) {
                    sum += horizontal[tap] * input[(row * width) + x[(column * taps) + tap]];
                }
                scratch[(row * width) + column] = sum;
            }
        }
        for (std::size_t row = 0; row < height; ++row) {
            for (std::size_t column = 0; column < width; ++column) {
                double sum = 0.0;
                for (std::size_t tap = 0; tap < taps; ++tap) {
                    sum += vertical[tap] * scratch[(y[(row * taps) + tap] * width) + column];
                }
                output[(row * width) + column] = sum;
            }
        }
    }
};

Plane csfKernel(double b) {
    Plane kernel;
    kernel.reserve((2 * kColorRadius) + 1);
    for (int i = -kColorRadius; i <= kColorRadius; ++i) {
        const double distance = static_cast<double>(i) / kPpd;
        kernel.push_back(std::exp(-kPiSquared * distance * distance / b)); // Eq. 4.
    }
    return kernel;
}

void normalize(Plane& kernel) {
    const double sum = std::accumulate(kernel.begin(), kernel.end(), 0.0);
    for (double& value : kernel) {
        value /= sum;
    }
}

struct Filters {
    std::array<Plane, 4> csf{csfKernel(0.0047), csfKernel(0.0053), csfKernel(0.04),
                             csfKernel(0.025)};
    double yellowWeight = 0.0;
    Plane gaussian;
    Plane edge;
    Plane point;

    Filters() {
        // Eq. 4's radial 2D mixture is a sum of separable Gaussians, not the outer product
        // of a mixed 1D kernel (which would add spurious cross terms).
        const double sum1 = std::accumulate(csf[2].begin(), csf[2].end(), 0.0);
        const double sum2 = std::accumulate(csf[3].begin(), csf[3].end(), 0.0);
        const double mass1 = 34.1 * std::sqrt(std::numbers::pi / 0.04) * sum1 * sum1;
        const double mass2 = 13.5 * std::sqrt(std::numbers::pi / 0.025) * sum2 * sum2;
        yellowWeight = mass1 / (mass1 + mass2);
        for (auto& kernel : csf) {
            normalize(kernel);
        }
        constexpr double kSigma = 0.5 * 0.082 * kPpd;
        constexpr double kVariance = kSigma * kSigma;
        for (int i = -kFeatureRadius; i <= kFeatureRadius; ++i) {
            const double position = i;
            const double g = std::exp(-position * position / (2.0 * kVariance));
            gaussian.push_back(g);
            edge.push_back(-position * g);
            point.push_back(((position * position) - kVariance) * g);
        }
        normalize(gaussian);
        for (auto* kernel : {&edge, &point}) {
            double positive = 0.0;
            double negative = 0.0;
            for (const double value : *kernel) {
                (value > 0.0 ? positive : negative) += value;
            }
            for (double& value : *kernel) {
                value /= value > 0.0 ? positive : -negative;
            }
        }
    }
};

Planes filteredLab(const Planes& opponent, Convolution& convolution, const Filters& filters) {
    const std::size_t count = opponent[0].size();
    Planes filtered{Plane(count), Plane(count), Plane(count)};
    for (std::size_t c = 0; c < 3; ++c) {
        convolution.apply(opponent[c], filtered[c], filters.csf[c], filters.csf[c]);
    }
    Plane secondYellow(count);
    convolution.apply(opponent[2], secondYellow, filters.csf[3], filters.csf[3]);
    for (std::size_t i = 0; i < count; ++i) {
        filtered[2][i] = (filters.yellowWeight * filtered[2][i]) +
                         ((1.0 - filters.yellowWeight) * secondYellow[i]);
        const auto lab = huntLab(opponentToRgb({filtered[0][i], filtered[1][i], filtered[2][i]}));
        for (std::size_t c = 0; c < 3; ++c) {
            filtered[c][i] = lab[c];
        }
    }
    return filtered;
}

std::array<Plane, 2> features(std::span<const double> luminance, Convolution& convolution,
                              const Filters& filters) {
    const std::size_t count = luminance.size();
    std::array<Plane, 2> magnitudes{Plane(count), Plane(count)};
    Plane horizontal(count);
    Plane vertical(count);
    const std::array<const Plane*, 2> derivatives{&filters.edge, &filters.point};
    for (std::size_t feature = 0; feature < derivatives.size(); ++feature) {
        convolution.apply(luminance, horizontal, *derivatives[feature], filters.gaussian);
        convolution.apply(luminance, vertical, filters.gaussian, *derivatives[feature]);
        for (std::size_t i = 0; i < count; ++i) {
            magnitudes[feature][i] = std::hypot(horizontal[i], vertical[i]);
        }
    }
    return magnitudes;
}

} // namespace

Result<Comparison> compare(const Image& reference, const Image& candidate) {
    const std::uint64_t count64 = std::uint64_t{reference.width} * reference.height;
    if (reference.width == 0 || reference.height == 0 || reference.width != candidate.width ||
        reference.height != candidate.height ||
        count64 > std::numeric_limits<std::size_t>::max() / 3) {
        return makeError(ErrorCode::InvalidArgument, "FLIP: incompatible or empty dimensions");
    }
    const auto count = static_cast<std::size_t>(count64);
    auto ref = opponentPlanes(reference, count);
    if (!ref) {
        return std::unexpected(ref.error());
    }
    auto test = opponentPlanes(candidate, count);
    if (!test) {
        return std::unexpected(test.error());
    }
    const Filters filters;
    Convolution colorConvolution(reference.width, reference.height, kColorRadius);
    const auto refLab = filteredLab(*ref, colorConvolution, filters);
    const auto testLab = filteredLab(*test, colorConvolution, filters);
    Convolution featureConvolution(reference.width, reference.height, kFeatureRadius);
    const auto refFeatures = features((*ref)[0], featureConvolution, filters);
    const auto testFeatures = features((*test)[0], featureConvolution, filters);
    const double maximum = std::pow(hyab(huntLab({0.0, 1.0, 0.0}), huntLab({0.0, 0.0, 1.0})), 0.7);
    Comparison result{.error = std::vector<float>(count)};
    double sum = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double distance = std::pow(hyab({refLab[0][i], refLab[1][i], refLab[2][i]},
                                              {testLab[0][i], testLab[1][i], testLab[2][i]}),
                                         0.7);
        const double color = distance < 0.4 * maximum
                                 ? distance * 0.95 / (0.4 * maximum)
                                 : 0.95 + (0.05 * (distance - (0.4 * maximum)) / (0.6 * maximum));
        const double feature =
            std::sqrt(std::max(std::abs(refFeatures[0][i] - testFeatures[0][i]),
                               std::abs(refFeatures[1][i] - testFeatures[1][i])) /
                      std::numbers::sqrt2);
        // Bound round-off at the mathematical [0, 1] limits before exponentiation (eq. 10).
        const auto error = static_cast<float>(
            std::pow(std::clamp(color, 0.0, 1.0), 1.0 - std::clamp(feature, 0.0, 1.0)));
        result.error[i] = error;
        sum += error;
    }
    result.mean = sum / static_cast<double>(count);
    auto ordered = result.error;
    const std::size_t rank =
        count - (count / 20) - 1; // ceil(0.95 * count) - 1, without FP rounding.
    std::nth_element(ordered.begin(), ordered.begin() + static_cast<std::ptrdiff_t>(rank),
                     ordered.end());
    result.p95 = ordered[rank];
    return result;
}

} // namespace kagami::test::ldr_flip
