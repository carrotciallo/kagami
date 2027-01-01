// SPDX-License-Identifier: Apache-2.0
#pragma once

// Picture metrics on linear radiance (docs/bench.md §3). They compare luminance as shown,
// y / (y + 2 k) with k the luminance that the exposure of the test turns into middle gray, so that
// dark and bright places count as the eye sees them and a display does not matter.

#include "plan.hpp"

#include <kagami/core/jobs.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

namespace kagami::bench {

inline constexpr std::uint32_t kBlock = 8;
/// Ticks within which a pixel counts as just uncovered.
inline constexpr std::uint32_t kUncoveredTicks = 4;

/// A path-traced image of one tick, at half the size of the frames: that takes a quarter of the
/// time, and what the metrics look for is larger than a pixel.
struct Reference {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<float> radiance;     ///< RGBA per pixel, linear Rec.2020 nits.
    std::vector<float> radianceHalf; ///< The same of the first half of the samples.
    std::vector<float> depth;        ///< Reverse-Z.
    std::vector<float> depthEarlier; ///< That of kUncoveredTicks before.
};
/// The reference in `path`, unless it is of another test or sample count.
[[nodiscard]] std::optional<Reference> loadReference(const std::filesystem::path& path,
                                                     const Test& test, std::uint32_t samples);
[[nodiscard]] Result<void> saveReference(const std::filesystem::path& path, const Test& test,
                                         std::uint32_t samples, const Reference& reference);

/// Luminance of linear Rec.2020 radiance, 0 where it is not a number.
[[nodiscard]] float luminanceOf(std::span<const float, 4> rgba) noexcept;
/// Pixel `i` of an RGBA image.
[[nodiscard]] inline std::span<const float, 4> pixelAt(std::span<const float> rgba, std::size_t i) {
    return rgba.subspan(i * 4).first<4>();
}
/// Luminance as shown, 0 to 1.
[[nodiscard]] float shown(float luminance, float ev100) noexcept;

/// Consecutive frames of one test, as they come.
class Recorder {
public:
    struct Rect { ///< In pixels of the frames.
        std::uint32_t left;
        std::uint32_t top;
        std::uint32_t right;
        std::uint32_t bottom;
    };

    Recorder(JobSystem& jobs, std::uint32_t width, std::uint32_t height, float ev100);

    void add(std::span<const float> rgba);
    /// The metrics of `region` in percent. Those without a reference are only there with one.
    [[nodiscard]] std::array<std::optional<float>, kMetricCount>
    measure(const Region& region, const Reference* reference) const;
    /// Standard deviation over time of each block, as shown.
    [[nodiscard]] std::vector<float> blockChange() const;

private:
    struct Sums {
        double sum = 0.0;
        double squares = 0.0;
    };

    template <typename Set>
    void compare(const Rect& region, const Reference& reference, const Set& set) const;

    JobSystem* jobs_;
    std::uint32_t width_;
    std::uint32_t height_;
    float ev100_;
    std::uint32_t frames_ = 0;
    std::vector<float> last_;    ///< Luminance by pixel.
    std::vector<float> sum_;     ///< By pixel.
    std::vector<float> squares_; ///< By pixel.
    std::vector<Sums> blocks_;   ///< Of block means; whole blocks only.
};

} // namespace kagami::bench
