// SPDX-License-Identifier: Apache-2.0
#include "metrics.hpp"

#include "percentile.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>

namespace kagami::bench {
namespace {

constexpr std::uint32_t kMagic = 0x3246524B; // "KRF2".
constexpr std::uint32_t kRowsPerJob = 32;
constexpr float kPercent = 100.0F;
constexpr double kWorst = 0.99;

[[nodiscard]] Recorder::Rect pixelsOf(const Region& region, std::uint32_t width,
                                      std::uint32_t height) {
    const auto at = [](float share, std::uint32_t size) {
        return static_cast<std::uint32_t>(share * static_cast<float>(size));
    };
    return {at(region.rect[0], width), at(region.rect[1], height), at(region.rect[2], width),
            at(region.rect[3], height)};
}

[[nodiscard]] float deviation(double sum, double squares, double count) {
    const double mean = sum / count;
    return static_cast<float>(std::sqrt(std::max((squares / count) - (mean * mean), 0.0)));
}

struct Mean {
    double sum = 0.0;
    std::uint64_t count = 0;

    void add(float value) {
        sum += value;
        ++count;
    }
    /// Too few pixels say nothing.
    [[nodiscard]] std::optional<float> percent(std::uint64_t least) const {
        return count < least
                   ? std::nullopt
                   : std::optional(static_cast<float>(sum / static_cast<double>(count)) * kPercent);
    }
};

[[nodiscard]] float nearer(float a, float b) noexcept {
    return std::max(a, b) / std::max(std::min(a, b), 1e-9F); // Reverse-Z: a ratio of distances.
}

/// Whether the surface at a pixel ends within a pixel, which are two of the frames.
[[nodiscard]] bool byEdge(const Reference& r, std::uint32_t x, std::uint32_t y) {
    constexpr float kStep = 1.03F;
    const auto depth = [&](std::uint32_t px, std::uint32_t py) {
        return r.depth[(std::size_t{py} * r.width) + px];
    };
    const float here = depth(x, y);
    const std::uint32_t left = x < 1 ? 0 : x - 1;
    const std::uint32_t top = y < 1 ? 0 : y - 1;
    const std::uint32_t right = std::min(x + 1, r.width - 1);
    const std::uint32_t bottom = std::min(y + 1, r.height - 1);
    return nearer(here, depth(left, y)) > kStep || nearer(here, depth(right, y)) > kStep ||
           nearer(here, depth(x, top)) > kStep || nearer(here, depth(x, bottom)) > kStep;
}

} // namespace

std::optional<Reference> loadReference(const std::filesystem::path& path, const Test& test,
                                       std::uint32_t samples) {
    if (!std::filesystem::exists(path)) {
        return std::nullopt;
    }
    const auto bytes = platform::readFile(path);
    if (!bytes) {
        return std::nullopt;
    }
    Reference out;
    std::array<std::uint32_t, 4> header{};
    std::string id(test.id.size(), '\0');
    std::size_t at = sizeof(header) + id.size();
    if (bytes->size() < at) {
        return std::nullopt;
    }
    std::memcpy(header.data(), bytes->data(), sizeof(header));
    std::memcpy(id.data(), std::span(*bytes).subspan(sizeof(header)).data(), id.size());
    const std::size_t pixels = std::size_t{header[1]} * header[2];
    if (header[0] != kMagic || header[3] != samples || id != test.id ||
        bytes->size() != at + (pixels * 10 * sizeof(float))) {
        return std::nullopt;
    }
    out.width = header[1];
    out.height = header[2];
    const auto take = [&](std::vector<float>& into, std::size_t count) {
        into.resize(count);
        std::memcpy(into.data(), std::span(*bytes).subspan(at).data(), count * sizeof(float));
        at += count * sizeof(float);
    };
    take(out.radiance, pixels * 4);
    take(out.radianceHalf, pixels * 4);
    take(out.depth, pixels);
    take(out.depthEarlier, pixels);
    return out;
}

Result<void> saveReference(const std::filesystem::path& path, const Test& test,
                           std::uint32_t samples, const Reference& reference) {
    BinaryWriter out;
    out.u32(kMagic);
    out.u32(reference.width);
    out.u32(reference.height);
    out.u32(samples);
    out.bytes(std::as_bytes(std::span(test.id)));
    for (const auto* plane : {&reference.radiance, &reference.radianceHalf, &reference.depth,
                              &reference.depthEarlier}) {
        out.bytes(std::as_bytes(std::span(*plane)));
    }
    return platform::writeFileAtomic(path, out.take());
}

float luminanceOf(std::span<const float, 4> rgba) noexcept {
    const float y = (0.2627F * rgba[0]) + (0.6780F * rgba[1]) + (0.0593F * rgba[2]);
    return std::isfinite(y) ? std::max(y, 0.0F) : 0.0F;
}

float shown(float luminance, float ev100) noexcept {
    // A reflected-light meter calibrated to K = 12.5.
    return luminance / (luminance + (0.25F * std::exp2(ev100)));
}

Recorder::Recorder(JobSystem& jobs, std::uint32_t width, std::uint32_t height, float ev100)
    : jobs_(&jobs), width_(width), height_(height), ev100_(ev100),
      last_(std::size_t{width} * height), sum_(last_.size()), squares_(last_.size()),
      blocks_(std::size_t{width / kBlock} * (height / kBlock)) {}

void Recorder::add(std::span<const float> rgba) {
    jobs_->parallelFor(
        height_ / kBlock, kRowsPerJob / kBlock, [&](std::uint32_t begin, std::uint32_t end) {
            std::vector<double> row(width_ / kBlock);
            for (std::uint32_t block = begin; block < end; ++block) {
                std::ranges::fill(row, 0.0);
                for (std::uint32_t y = block * kBlock; y < (block + 1) * kBlock; ++y) {
                    for (std::uint32_t x = 0; x < width_ / kBlock * kBlock; ++x) {
                        const std::size_t i = (std::size_t{y} * width_) + x;
                        last_[i] = luminanceOf(pixelAt(rgba, i));
                        const float value = shown(last_[i], ev100_);
                        sum_[i] += value;
                        squares_[i] += value * value;
                        row[x / kBlock] += value;
                    }
                }
                for (std::size_t x = 0; x < row.size(); ++x) {
                    const double mean = row[x] / (kBlock * kBlock);
                    Sums& sums = blocks_[(block * row.size()) + x];
                    sums.sum += mean;
                    sums.squares += mean * mean;
                }
            }
        });
    ++frames_;
}

std::vector<float> Recorder::blockChange() const {
    std::vector<float> out(blocks_.size());
    std::ranges::transform(blocks_, out.begin(),
                           [this](const Sums& s) { return deviation(s.sum, s.squares, frames_); });
    return out;
}

template <typename Set>
void Recorder::compare(const Rect& region, const Reference& reference, const Set& set) const {
    constexpr std::uint32_t kHalfBlock = kBlock / 2;
    const auto at = [&](std::uint32_t x, std::uint32_t y) {
        return (std::size_t{y} * reference.width) + x;
    };
    const auto wanted = [&](std::uint32_t x, std::uint32_t y) {
        return luminanceOf(pixelAt(reference.radiance, at(x, y)));
    };
    const auto there = [&](std::uint32_t x, std::uint32_t y) {
        const std::size_t i = (std::size_t{y} * 2 * width_) + (std::size_t{x} * 2);
        return (last_[i] + last_[i + 1] + last_[i + width_] + last_[i + width_ + 1]) / 4.0F;
    };
    const std::uint32_t right = region.right / 2;
    const std::uint32_t bottom = region.bottom / 2;
    std::vector<double> distances;
    Mean error;
    Mean trail;
    for (std::uint32_t top = region.top / 2; top + kHalfBlock <= bottom; top += kHalfBlock) {
        for (std::uint32_t left = region.left / 2; left + kHalfBlock <= right; left += kHalfBlock) {
            // Means of the radiance, so that the noise of the reference averages out.
            float mean = 0.0F;
            float meanWanted = 0.0F;
            std::uint32_t uncovered = 0;
            for (std::uint32_t k = 0; k < kHalfBlock * kHalfBlock; ++k) {
                const std::uint32_t x = left + (k % kHalfBlock);
                const std::uint32_t y = top + (k / kHalfBlock);
                mean += there(x, y) / (kHalfBlock * kHalfBlock);
                meanWanted += wanted(x, y) / (kHalfBlock * kHalfBlock);
                // Farther than what was here: what covered it has left.
                const std::size_t i = at(x, y);
                uncovered += reference.depthEarlier[i] > reference.depth[i] * 1.05F ? 1U : 0U;
            }
            const float distance = std::abs(shown(mean, ev100_) - shown(meanWanted, ev100_));
            distances.push_back(distance);
            error.add(distance);
            if (uncovered == kHalfBlock * kHalfBlock) {
                trail.add(distance);
            }
        }
    }
    // The halves of the samples have noise of their own, which a product of the two does not hold.
    const auto halves = [&](std::uint32_t x, std::uint32_t y) {
        const float first = luminanceOf(pixelAt(reference.radianceHalf, at(x, y)));
        const float second = std::max((2.0F * wanted(x, y)) - first, 0.0F);
        return std::array{shown(first, ev100_), shown(second, ev100_)};
    };
    Mean outline;
    double product = 0.0;
    double squares = 0.0;
    for (std::uint32_t y = region.top / 2; y + 1 < bottom; ++y) {
        for (std::uint32_t x = region.left / 2; x + 1 < right; ++x) {
            const float value = shown(there(x, y), ev100_);
            const auto goal = halves(x, y);
            if (byEdge(reference, x, y)) {
                outline.add((value - goal[0]) * (value - goal[1]));
                continue;
            }
            for (const auto& [dx, dy] : {std::pair{1U, 0U}, {0U, 1U}}) {
                const auto next = halves(x + dx, y + dy);
                const double first = next[0] - goal[0];
                const double second = next[1] - goal[1];
                product += (first + second) / 2 * (shown(there(x + dx, y + dy), ev100_) - value);
                squares += first * second;
            }
        }
    }
    set(Metric::Blotch, static_cast<float>(app::percentile(distances, kWorst)) * kPercent);
    set(Metric::Error, error.percent(1));
    set(Metric::Outline, outline.percent(64).transform([](float squared) {
        return std::sqrt(std::max(squared, 0.0F) * kPercent);
    }));
    set(Metric::Trail, trail.percent(16));
    if (squares > 0.0) {
        set(Metric::Detail, static_cast<float>(product / squares) * kPercent);
    }
}

std::array<std::optional<float>, kMetricCount> Recorder::measure(const Region& region,
                                                                 const Reference* reference) const {
    std::array<std::optional<float>, kMetricCount> out;
    const auto set = [&](Metric metric, std::optional<float> value) {
        out.at(static_cast<std::size_t>(metric)) = value;
    };
    const Rect r = pixelsOf(region, width_, height_);
    const std::vector<float> change = blockChange();
    std::vector<double> changes;
    for (std::uint32_t y = r.top / kBlock; y < r.bottom / kBlock; ++y) {
        for (std::uint32_t x = r.left / kBlock; x < r.right / kBlock; ++x) {
            changes.push_back(change[(std::size_t{y} * (width_ / kBlock)) + x]);
        }
    }
    Mean flicker;
    for (std::uint32_t y = r.top; y < r.bottom; ++y) {
        for (std::uint32_t x = r.left; x < r.right; ++x) {
            const std::size_t i = (std::size_t{y} * width_) + x;
            flicker.add(deviation(sum_[i], squares_[i], frames_));
        }
    }
    set(Metric::Flicker, flicker.percent(1));
    set(Metric::Boiling, static_cast<float>(app::percentile(changes, kWorst)) * kPercent);
    if (reference != nullptr) {
        compare(r, *reference, set);
    }
    return out;
}

} // namespace kagami::bench
