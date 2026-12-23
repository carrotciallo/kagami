// SPDX-License-Identifier: Apache-2.0
#include <kagami/audio/reverb.hpp>
#include <kagami/audio/sound.hpp>
#include <kagami/core/random.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <numeric>

namespace kagami::audio {
namespace {

constexpr float kLowCrossover = 800.0F;
constexpr float kHighCrossover = 8000.0F;
/// Of the energy: -60 dB.
constexpr float kTail = 1.0e-6F;

/// Second-order Butterworth filter.
struct Biquad {
    std::array<double, 3> b{};
    std::array<double, 2> a{};
    std::array<double, 2> state{};

    float process(float in) {
        const double x = in;
        const double y = (b[0] * x) + state[0];
        state[0] = (b[1] * x) - (a[0] * y) + state[1];
        state[1] = (b[2] * x) - (a[1] * y);
        return static_cast<float>(y);
    }
};

[[nodiscard]] Biquad lowPass(float frequency) {
    const double w = 2.0 * std::numbers::pi * frequency / kSampleRate;
    const double alpha = std::sin(w) / std::numbers::sqrt2;
    const double c = std::cos(w);
    const double norm = 1.0 / (1.0 + alpha);
    return {.b = {0.5 * (1.0 - c) * norm, (1.0 - c) * norm, 0.5 * (1.0 - c) * norm},
            .a = {-2.0 * c * norm, (1.0 - alpha) * norm}};
}

[[nodiscard]] Biquad highPass(float frequency) {
    const double w = 2.0 * std::numbers::pi * frequency / kSampleRate;
    const double alpha = std::sin(w) / std::numbers::sqrt2;
    const double c = std::cos(w);
    const double norm = 1.0 / (1.0 + alpha);
    return {.b = {0.5 * (1.0 + c) * norm, -(1.0 + c) * norm, 0.5 * (1.0 + c) * norm},
            .a = {-2.0 * c * norm, (1.0 - alpha) * norm}};
}

[[nodiscard]] float sum(const std::array<float, kBands>& bands) {
    return std::reduce(bands.begin(), bands.end());
}

} // namespace

ReverbShaper::ReverbShaper() {
    for (std::size_t ear = 0; ear < noise_.size(); ++ear) {
        auto& bands = noise_.at(ear);
        std::ranges::for_each(bands, [](auto& band) { band.resize(kMaxReverbFrames); });
        Pcg32 random(0x6B6167616D69ULL, ear);
        Biquad low = lowPass(kLowCrossover);
        Biquad middleLow = highPass(kLowCrossover);
        Biquad middleHigh = lowPass(kHighCrossover);
        Biquad high = highPass(kHighCrossover);
        const auto white = [&random] { // uniform in ±sqrt(3)
            return std::numbers::sqrt3_v<float> * ((2.0F * random.nextFloat01()) - 1.0F);
        };
        // Independent bands: those of one signal would cancel where they overlap.
        for (std::size_t i = 0; i < kMaxReverbFrames; ++i) {
            bands[0][i] = low.process(white());
            bands[1][i] = middleHigh.process(middleLow.process(white()));
            bands[2][i] = high.process(white());
        }
    }
}

ReverbResponse ReverbShaper::shape(std::span<const std::array<float, kBands>> energies,
                                   std::uint32_t binFrames) const {
    energies =
        energies.first(std::min<std::size_t>(energies.size(), (kMaxReverbFrames / binFrames) - 1));
    float total = 0.0F;
    for (const auto& bin : energies) {
        total += sum(bin);
    }
    if (!(total > 0.0F)) {
        return {};
    }
    float left = 0.0F;
    while (left + sum(energies.back()) < total * kTail) {
        left += sum(energies.back());
        energies = energies.first(energies.size() - 1);
    }
    // White noise of variance v and length n passes the energy v n at every frequency.
    const float scale = static_cast<float>(kBands) / (total * static_cast<float>(binFrames));
    const auto amplitude = [&](std::size_t bin, std::size_t band) {
        return bin < energies.size() ? std::sqrt(energies[bin].at(band) * scale) : 0.0F;
    };
    ReverbResponse response;
    response.left.resize((energies.size() + 1) * binFrames);
    response.right.resize(response.left.size());
    const std::array ears{std::span(response.left), std::span(response.right)};
    // From the centre of one bin to the centre of the next; the first half bin stays level.
    const std::size_t half = binFrames / 2;
    for (std::size_t band = 0; band < kBands; ++band) {
        for (std::size_t bin = 0; bin <= energies.size(); ++bin) {
            const float from = amplitude(bin == 0 ? 0 : bin - 1, band);
            const float step = (amplitude(bin, band) - from) / static_cast<float>(binFrames);
            const std::size_t begin = bin == 0 ? 0 : (bin * binFrames) - half;
            const std::size_t count = bin == 0 ? half : binFrames;
            for (std::size_t ear = 0; ear < ears.size(); ++ear) {
                const auto noise = std::span(noise_.at(ear).at(band)).subspan(begin, count);
                const auto out = ears.at(ear).subspan(begin, count);
                for (std::size_t i = 0; i < count; ++i) {
                    out[i] += noise[i] * (from + (step * static_cast<float>(i)));
                }
            }
        }
    }
    return response;
}

} // namespace kagami::audio
